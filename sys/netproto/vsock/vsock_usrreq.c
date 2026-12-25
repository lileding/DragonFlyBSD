/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include <sys/param.h>
#include <sys/caps.h>
#include <sys/kernel.h>
#include <sys/limits.h>
#include <sys/malloc.h>
#include <sys/mbuf.h>
#include <sys/mutex2.h>
#include <sys/protosw.h>
#include <sys/proc.h>
#include <sys/resourcevar.h>
#include <sys/refcount.h>
#include <sys/socket.h>
#include <sys/socketvar.h>
#include <sys/socketvar2.h>
#include <sys/sockio.h>
#include <sys/systm.h>
#include <sys/thread.h>
#include <sys/thread2.h>
#include <sys/time.h>

#include <net/netmsg2.h>
#include <netproto/vsock/vsock_var.h>

static MALLOC_DEFINE(M_VSOCK_PCB, "vsockpcb", "AF_VSOCK protocol control blocks");

static uint32_t vsock_next_eph_port = VSOCK_MIN_EPH_PORT;

static void	vsock_close_task(void *, int);
static int	vsock_flush_tx_unlock(struct vsock_pcb *);

/* The connection list pins queued PCBs. Only the worker needs another ref. */
static TAILQ_HEAD(, vsock_pcb) vsock_retryq =
    TAILQ_HEAD_INITIALIZER(vsock_retryq);
static struct timeout_task vsock_retry_task;
static unsigned int vsock_nretry;

static __inline void
vpcb_ref(struct vsock_pcb *vpcb)
{
	refcount_acquire(&vpcb->vpcb_refcnt);
}

static __inline void
vpcb_drop(struct vsock_pcb *vpcb)
{
	if (refcount_release(&vpcb->vpcb_refcnt)) {
		callout_terminate(&vpcb->vpcb_timer);
		mtx_uninit(&vpcb->vpcb_mtx);
		kfree(vpcb, M_VSOCK_PCB);
	}
}

static __inline uint32_t
vpcb_tx_credit(const struct vsock_pcb *vpcb)
{
	uint32_t in_flight = vpcb->vpcb_tx_cnt - vpcb->vpcb_peer_fwd_cnt;

	if (vpcb->vpcb_peer_buf_alloc > in_flight)
		return (vpcb->vpcb_peer_buf_alloc - in_flight);
	return (0);
}

static void
vsock_so_disconnect(struct socket *so)
{
	lwkt_gettoken(&so->so_snd.ssb_token);
	soisdisconnected(so);
	lwkt_reltoken(&so->so_snd.ssb_token);
}

static int
vsock_dispatch_pkt(bool is_loopback, struct vsock_pkt *pkt)
{
	if (pkt == NULL)
		return (ENOMEM);
	if (is_loopback)
		return (vsock_loopback_send(pkt));
	return (vsock_transport_send(pkt));
}

static struct vsock_pkt *
vsock_make_ctrl_pkt(uint32_t src_cid, uint32_t src_port,
    uint32_t dst_cid, uint32_t dst_port, uint16_t op, uint32_t flags,
    uint32_t buf_alloc, uint32_t fwd_cnt, int mflags)
{
	struct vsock_pkt *pkt;

	pkt = vsock_pkt_alloc(mflags);
	if (pkt == NULL)
		return (NULL);
	pkt->src_cid = src_cid;
	pkt->dst_cid = dst_cid;
	pkt->src_port = src_port;
	pkt->dst_port = dst_port;
	pkt->type = VIRTIO_VSOCK_TYPE_STREAM;
	pkt->op = op;
	pkt->flags = flags;
	pkt->buf_alloc = buf_alloc;
	pkt->fwd_cnt = fwd_cnt;
	return (pkt);
}

static struct vsock_pkt *
vsock_make_vpcb_pkt(const struct vsock_pcb *vpcb, uint16_t op,
    uint32_t flags, int mflags)
{
	uint32_t buf_alloc = (op == VIRTIO_VSOCK_OP_RST) ? 0 : vpcb->vpcb_buf_alloc;
	uint32_t fwd_cnt = (op == VIRTIO_VSOCK_OP_RST) ? 0 : vpcb->vpcb_fwd_cnt;

	return (vsock_make_ctrl_pkt(vpcb->vpcb_local_cid, vpcb->vpcb_local_port,
	    vpcb->vpcb_peer_cid, vpcb->vpcb_peer_port, op, flags,
	    buf_alloc, fwd_cnt, mflags));
}

static void
vsock_send_rst_reply(const struct vsock_pkt *in_pkt, bool is_loopback)
{
	struct vsock_pkt *pkt;

	if (in_pkt->op == VIRTIO_VSOCK_OP_RST)
		return;
	pkt = vsock_make_ctrl_pkt((uint32_t)in_pkt->dst_cid, in_pkt->dst_port,
	    (uint32_t)in_pkt->src_cid, in_pkt->src_port, VIRTIO_VSOCK_OP_RST,
	    0, 0, 0, M_WAITOK);
	vsock_dispatch_pkt(is_loopback, pkt);
}

static void
vsock_getaddr(netmsg_t msg, struct sockaddr **name, bool peer)
{
	struct vsock_pcb *vpcb = msg->base.nm_so->so_pcb;
	struct sockaddr_vm svm = {
		.svm_len = sizeof(svm),
		.svm_family = AF_VSOCK
	};

	if (vpcb == NULL) {
		lwkt_replymsg(&msg->lmsg, EINVAL);
		return;
	}
	mtx_lock(&vpcb->vpcb_mtx);
	svm.svm_cid = peer ? vpcb->vpcb_peer_cid : vpcb->vpcb_local_cid;
	svm.svm_port = peer ? vpcb->vpcb_peer_port : vpcb->vpcb_local_port;
	mtx_unlock(&vpcb->vpcb_mtx);
	*name = dup_sockaddr((const struct sockaddr *)&svm);
	lwkt_replymsg(&msg->lmsg, 0);
}

static int
vsock_validate_sockaddr(const struct sockaddr *sa, struct sockaddr_vm *out)
{
	const struct sockaddr_vm *svm;

	if (sa == NULL || sa->sa_len != sizeof(struct sockaddr_vm))
		return (EINVAL);
	if (sa->sa_family != AF_VSOCK)
		return (EAFNOSUPPORT);
	svm = (const struct sockaddr_vm *)sa;
	if (svm->svm_reserved1 != 0)
		return (EINVAL);
	*out = *svm;
	return (0);
}

static void
vsock_unqueue_retry(struct vsock_pcb *p)
{
	KKASSERT(mtx_owned(&vsock_tbl_mtx));
	TAILQ_REMOVE(&vsock_retryq, p, vpcb_retry_link);
	p->vpcb_retry_link.tqe_prev = NULL;
	vsock_nretry--;
}

/* Retry each waiting stream at most once per pass, without copying data. */
static void
vsock_retry(void *arg __unused, int pending __unused)
{
	struct vsock_pcb *p;
	unsigned int n;

	mtx_lock(&vsock_tbl_mtx);
	n = MIN(vsock_nretry, 64);
	while (n-- && (p = TAILQ_FIRST(&vsock_retryq)) != NULL) {
		vsock_unqueue_retry(p);
		vpcb_ref(p);
		mtx_unlock(&vsock_tbl_mtx);
		mtx_lock(&p->vpcb_mtx);
		vsock_flush_tx_unlock(p);
		vpcb_drop(p);
		mtx_lock(&vsock_tbl_mtx);
	}
	if (!TAILQ_EMPTY(&vsock_retryq))
		taskqueue_enqueue_timeout(taskqueue_thread[0],
		    &vsock_retry_task, MAX(hz / 100, 1));
	mtx_unlock(&vsock_tbl_mtx);
}

void
vsock_retry_init(void)
{
	TIMEOUT_TASK_INIT(taskqueue_thread[0], &vsock_retry_task, 0,
	    vsock_retry, NULL);
}

void
vsock_core_tx_space(void)
{
	taskqueue_enqueue_timeout(taskqueue_thread[0], &vsock_retry_task, 0);
}

static void
vsock_queue_retry(struct vsock_pcb *p)
{
	mtx_lock(&vsock_tbl_mtx);
	if (p->vpcb_in_conn && p->vpcb_retry_link.tqe_prev == NULL) {
		TAILQ_INSERT_TAIL(&vsock_retryq, p, vpcb_retry_link);
		if (++vsock_nretry == 1)
			taskqueue_enqueue_timeout(taskqueue_thread[0],
			    &vsock_retry_task, MAX(hz / 100, 1));
	}
	mtx_unlock(&vsock_tbl_mtx);
}

static void
vsock_conn_remove_locked(struct vsock_pcb *vpcb)
{
	KKASSERT(mtx_owned(&vsock_tbl_mtx));
	if (vpcb->vpcb_in_conn) {
		if (vpcb->vpcb_retry_link.tqe_prev != NULL)
			vsock_unqueue_retry(vpcb);
		LIST_REMOVE(vpcb, vpcb_conn_link);
		vpcb->vpcb_in_conn = false;
		vpcb_drop(vpcb);
	}
}

static void
vsock_table_remove_locked(struct vsock_pcb *vpcb)
{
	KKASSERT(mtx_owned(&vsock_tbl_mtx));
	if (vpcb->vpcb_in_bound) {
		LIST_REMOVE(vpcb, vpcb_bound_link);
		vpcb->vpcb_in_bound = false;
		vpcb_drop(vpcb);
	}
	vsock_conn_remove_locked(vpcb);
}

static struct vsock_pcb *
vsock_find_conn_locked(uint32_t local_cid, uint32_t local_port,
    uint32_t peer_cid, uint32_t peer_port)
{
	struct vsock_pcb *p;

	KKASSERT(mtx_owned(&vsock_tbl_mtx));
	LIST_FOREACH(p, &vsock_conn_list, vpcb_conn_link) {
		if (p->vpcb_local_cid == local_cid &&
		    p->vpcb_local_port == local_port &&
		    p->vpcb_peer_cid == peer_cid &&
		    p->vpcb_peer_port == peer_port)
			return (p);
	}
	return (NULL);
}

static bool
vsock_port_in_use(uint32_t cid, uint32_t port)
{
	struct vsock_pcb *p;

	LIST_FOREACH(p, &vsock_bound_list, vpcb_bound_link) {
		if (p->vpcb_local_port != port)
			continue;
		if (cid == VMADDR_CID_ANY ||
		    p->vpcb_local_cid == VMADDR_CID_ANY ||
		    p->vpcb_local_cid == cid)
			return (true);
	}
	LIST_FOREACH(p, &vsock_conn_list, vpcb_conn_link) {
		if (!p->vpcb_accepted && p->vpcb_local_port == port &&
		    (cid == VMADDR_CID_ANY || p->vpcb_local_cid == cid))
			return (true);
	}
	return (false);
}

static int
vsock_alloc_eph_port(uint32_t cid, uint32_t *portp)
{
	uint32_t start = vsock_next_eph_port;

	do {
		*portp = vsock_next_eph_port++;
		if (vsock_next_eph_port > VSOCK_MAX_EPH_PORT)
			vsock_next_eph_port = VSOCK_MIN_EPH_PORT;
		if (!vsock_port_in_use(cid, *portp))
			return (0);
	} while (vsock_next_eph_port != start);
	return (EADDRINUSE);
}

static struct vsock_pcb *
vsock_find_connected(uint32_t local_cid, uint32_t local_port,
    uint32_t peer_cid, uint32_t peer_port)
{
	struct vsock_pcb *p;

	mtx_lock(&vsock_tbl_mtx);
	p = vsock_find_conn_locked(local_cid, local_port, peer_cid, peer_port);
	if (p != NULL)
		vpcb_ref(p);
	mtx_unlock(&vsock_tbl_mtx);
	return (p);
}

/* Wildcard binds exclude a second bind on the same port. */
static struct socket *
vsock_find_listening(uint32_t cid, uint32_t port)
{
	struct vsock_pcb *p;
	struct socket *so = NULL;

	mtx_lock(&vsock_tbl_mtx);
	LIST_FOREACH(p, &vsock_bound_list, vpcb_bound_link) {
		if (p->vpcb_state == VSOCK_STATE_LISTENING &&
		    p->vpcb_local_port == port &&
		    (p->vpcb_local_cid == cid || p->vpcb_local_cid == VMADDR_CID_ANY)) {
			so = p->vpcb_so;
			soreference(so);
			break;
		}
	}
	mtx_unlock(&vsock_tbl_mtx);
	return (so);
}

bool
vsock_has_active_remote(void)
{
	struct vsock_pcb *p;

	KKASSERT(mtx_owned(&vsock_tbl_mtx));
	LIST_FOREACH(p, &vsock_conn_list, vpcb_conn_link) {
		if (!p->vpcb_is_loopback)
			return (true);
	}
	LIST_FOREACH(p, &vsock_bound_list, vpcb_bound_link) {
		if (p->vpcb_local_cid != VMADDR_CID_ANY &&
		    p->vpcb_local_cid != VMADDR_CID_LOCAL)
			return (true);
	}
	return (false);
}

static void
vsock_unconnect(struct vsock_pcb *p)
{
	vsock_conn_remove_locked(p);
	p->vpcb_state = p->vpcb_in_bound ? VSOCK_STATE_BOUND : VSOCK_STATE_CLOSED;
	p->vpcb_local_cid = p->vpcb_bound_cid;
	if (!p->vpcb_in_bound)
		p->vpcb_local_port = VMADDR_PORT_ANY;
	p->vpcb_peer_cid = VMADDR_CID_ANY;
	p->vpcb_peer_port = VMADDR_PORT_ANY;
}

/*
 * Leave the connection table exactly once. The socket and its bound
 * address remain valid until detach. A timeout can race a response.
 */
static void
vsock_close(struct vsock_pcb *vpcb, int error, bool reset)
{
	struct socket *so;
	struct vsock_pkt *rst = NULL;
	bool loopback, deferred;

	mtx_lock(&vsock_tbl_mtx);
	mtx_lock(&vpcb->vpcb_mtx);
	so = vpcb->vpcb_so;
	if (so == NULL || !vpcb->vpcb_in_conn ||
	    (error == ETIMEDOUT && vpcb->vpcb_state != VSOCK_STATE_CONNECTING &&
	    !vpcb->vpcb_detach_pending)) {
		mtx_unlock(&vpcb->vpcb_mtx);
		mtx_unlock(&vsock_tbl_mtx);
		return;
	}
	soreference(so);
	loopback = vpcb->vpcb_is_loopback;
	deferred = vpcb->vpcb_detach_pending;
	if (reset)
		rst = vsock_make_vpcb_pkt(vpcb, VIRTIO_VSOCK_OP_RST, 0, M_NOWAIT);
	if (vpcb->vpcb_state == VSOCK_STATE_CONNECTING)
		vsock_unconnect(vpcb);
	else {
		vpcb->vpcb_state = VSOCK_STATE_CLOSED;
		vsock_conn_remove_locked(vpcb);
	}
	mtx_unlock(&vpcb->vpcb_mtx);
	mtx_unlock(&vsock_tbl_mtx);

	if (error != 0)
		so->so_error = error;
	vsock_so_disconnect(so);
	sofree(so);
	if (rst != NULL)
		vsock_dispatch_pkt(loopback, rst);
	if (deferred)
		taskqueue_enqueue(taskqueue_thread[0], &vpcb->vpcb_close_task);
}

static void
vsock_timeout(void *arg)
{
	vsock_close(arg, ETIMEDOUT, true);
}

/*
 * One sender owns the head of the stream until the transport accepts it.
 * Dispatch takes the table lock, so drop the PCB lock and hold references
 * across it. Other senders append data or set flags for this loop to see.
 */
static int
vsock_flush_tx_unlock(struct vsock_pcb *vpcb)
{
	struct socket *so = vpcb->vpcb_so;
	struct vsock_pkt *pkt;
	uint32_t credit, chunk, fwd;
	uint16_t op;
	bool loopback = vpcb->vpcb_is_loopback, closing = false;
	int error = 0;

	if (so == NULL || vpcb->vpcb_tx_busy) {
		mtx_unlock(&vpcb->vpcb_mtx);
		return (0);
	}
	vpcb->vpcb_tx_busy = true;
	vpcb_ref(vpcb);
	soreference(so);
	while (vpcb->vpcb_state == VSOCK_STATE_CONNECTED) {
		chunk = 0;
		credit = vpcb_tx_credit(vpcb);
		lwkt_gettoken(&so->so_snd.ssb_token);
		if (so->so_snd.ssb_cc != 0 &&
		    (vpcb->vpcb_peer_shutdown & VIRTIO_VSOCK_SHUTDOWN_RCV)) {
			/* Discard unsent bytes without closing the RX side. */
			sbdrop(&so->so_snd.sb, so->so_snd.ssb_cc);
			sowwakeup(so);
		}
		/* Only a send shutdown needs to wait for queued data. */
		if (vpcb->vpcb_shutdown_pending && (so->so_snd.ssb_cc == 0 ||
		    !(vpcb->vpcb_local_shutdown & VIRTIO_VSOCK_SHUTDOWN_SEND))) {
			pkt = vsock_make_vpcb_pkt(vpcb, VIRTIO_VSOCK_OP_SHUTDOWN,
			    vpcb->vpcb_local_shutdown, M_NOWAIT);
		} else if (so->so_snd.ssb_cc != 0 && credit > 0) {
			chunk = MIN(credit, VSOCK_MAX_PKT_PAYLOAD);
			chunk = MIN(chunk, so->so_snd.ssb_cc);
			pkt = vsock_make_vpcb_pkt(vpcb, VIRTIO_VSOCK_OP_RW,
			    0, M_NOWAIT);
			if (pkt != NULL) {
				pkt->len = chunk;
				pkt->data = m_copym(so->so_snd.sb.sb_mb, 0,
				    chunk, M_NOWAIT);
				if (pkt->data == NULL) {
					vsock_pkt_free(pkt);
					pkt = NULL;
				}
			}
		} else if (so->so_snd.ssb_cc != 0 &&
		    !vpcb->vpcb_credit_req_sent) {
			pkt = vsock_make_vpcb_pkt(vpcb,
			    VIRTIO_VSOCK_OP_CREDIT_REQUEST, 0, M_NOWAIT);
		} else if (vpcb->vpcb_credit_pending) {
			pkt = vsock_make_vpcb_pkt(vpcb,
			    VIRTIO_VSOCK_OP_CREDIT_UPDATE, 0, M_NOWAIT);
		} else {
			lwkt_reltoken(&so->so_snd.ssb_token);
			break;
		}
		lwkt_reltoken(&so->so_snd.ssb_token);
		if (pkt == NULL) {
			error = ENOBUFS;
			break;
		}

		/* A peer may return credit before dispatch returns. */
		op = pkt->op;
		fwd = pkt->fwd_cnt;
		if (op == VIRTIO_VSOCK_OP_CREDIT_REQUEST)
			vpcb->vpcb_credit_req_sent = true;
		if (op == VIRTIO_VSOCK_OP_SHUTDOWN) {
			vpcb->vpcb_shutdown_pending = false;
			closing = pkt->flags == (VIRTIO_VSOCK_SHUTDOWN_RCV |
			    VIRTIO_VSOCK_SHUTDOWN_SEND);
		}
		vpcb->vpcb_tx_cnt += chunk;
		vpcb->vpcb_credit_pending = false;
		mtx_unlock(&vpcb->vpcb_mtx);
		error = vsock_dispatch_pkt(loopback, pkt);
		mtx_lock(&vpcb->vpcb_mtx);
		if (error == ENOBUFS) {
			/* No packet was accepted. Preserve concurrent updates. */
			vpcb->vpcb_tx_cnt -= chunk;
			vpcb->vpcb_credit_pending = true;
			if (op == VIRTIO_VSOCK_OP_CREDIT_REQUEST)
				vpcb->vpcb_credit_req_sent = false;
			if (op == VIRTIO_VSOCK_OP_SHUTDOWN)
				vpcb->vpcb_shutdown_pending = true;
		}
		if (error || closing || vpcb->vpcb_state != VSOCK_STATE_CONNECTED)
			break;
		vpcb->vpcb_last_fwd_cnt = fwd;
		if (chunk != 0) {
			lwkt_gettoken(&so->so_snd.ssb_token);
			sbdrop(&so->so_snd.sb, chunk);
			lwkt_reltoken(&so->so_snd.ssb_token);
			sowwakeup(so);
		}
	}
	if (error == ENOBUFS) {
		/* so_snd owns the data, so the caller must not resend it. */
		vpcb->vpcb_tx_busy = false;
		mtx_unlock(&vpcb->vpcb_mtx);
		vsock_queue_retry(vpcb);
		error = 0;
		goto out;
	}
	if (closing || error != 0) {
		mtx_unlock(&vpcb->vpcb_mtx);
		vsock_close(vpcb, error, error != 0);
		mtx_lock(&vpcb->vpcb_mtx);
	}
	vpcb->vpcb_tx_busy = false;
	mtx_unlock(&vpcb->vpcb_mtx);
out:
	sofree(so);
	vpcb_drop(vpcb);
	return (error);
}

static void
vsock_attach(netmsg_t msg)
{
	struct socket *so = msg->base.nm_so;
	struct pru_attach_info *ai = msg->attach.nm_ai;
	struct vsock_pcb *vpcb;
	int error = 0;

	KKASSERT(so->so_pcb == NULL);

	if (so->so_type != SOCK_STREAM) {
		lwkt_replymsg(&msg->lmsg, EPROTOTYPE);
		return;
	}

	if (so->so_snd.ssb_hiwat == 0 || so->so_rcv.ssb_hiwat == 0) {
		error = soreserve(so, VSOCK_DEFAULT_BUF_SIZE,
		    VSOCK_DEFAULT_BUF_SIZE, ai ? ai->sb_rlimit : NULL);
		if (error != 0) {
			lwkt_replymsg(&msg->lmsg, error);
			return;
		}
	}

	vpcb = kmalloc(sizeof(*vpcb), M_VSOCK_PCB, M_WAITOK | M_ZERO);
	mtx_init(&vpcb->vpcb_mtx, "vpcb");
	refcount_init(&vpcb->vpcb_refcnt, 1);
	callout_init_mp(&vpcb->vpcb_timer);
	TASK_INIT(&vpcb->vpcb_close_task, 0, vsock_close_task, so);

	vpcb->vpcb_so = so;
	vpcb->vpcb_local_cid = VMADDR_CID_ANY;
	vpcb->vpcb_bound_cid = VMADDR_CID_ANY;
	vpcb->vpcb_local_port = VMADDR_PORT_ANY;
	vpcb->vpcb_peer_cid = VMADDR_CID_ANY;
	vpcb->vpcb_peer_port = VMADDR_PORT_ANY;
	vpcb->vpcb_state = VSOCK_STATE_CLOSED;
	vpcb->vpcb_buf_alloc = (uint32_t)so->so_rcv.ssb_hiwat;
	vpcb->vpcb_buf_min = VSOCK_MIN_BUF_SIZE;
	vpcb->vpcb_buf_max = MAX(VSOCK_MAX_BUF_SIZE, vpcb->vpcb_buf_alloc);
	vpcb->vpcb_connect_timeout.tv_sec = 2;

	so->so_pcb = vpcb;
	soreference(so);
	lwkt_replymsg(&msg->lmsg, 0);
}

static void
vsock_bind(netmsg_t msg)
{
	struct socket *so = msg->base.nm_so;
	struct vsock_pcb *vpcb = so->so_pcb;
	struct sockaddr_vm svm;
	uint32_t cid, port;
	int error;

	if (vpcb == NULL) {
		lwkt_replymsg(&msg->lmsg, EINVAL);
		return;
	}

	error = vsock_validate_sockaddr(msg->bind.nm_nam, &svm);
	if (error != 0) {
		lwkt_replymsg(&msg->lmsg, error);
		return;
	}

	cid = svm.svm_cid;
	port = svm.svm_port;
	if (port < VSOCK_MIN_EPH_PORT) {
		error = caps_priv_check_td(msg->bind.nm_td,
		    SYSCAP_NONET_RESPORT);
		if (error != 0) {
			lwkt_replymsg(&msg->lmsg, error);
			return;
		}
	}

	mtx_lock(&vsock_tbl_mtx);
	mtx_lock(&vpcb->vpcb_mtx);
	if (cid != VMADDR_CID_ANY && cid != VMADDR_CID_LOCAL &&
	    cid != vsock_local_cid_locked()) {
		error = EADDRNOTAVAIL;
		goto out;
	}
	if (vpcb->vpcb_state != VSOCK_STATE_CLOSED || vpcb->vpcb_in_bound) {
		error = EINVAL;
		goto out;
	}

	if (port == VMADDR_PORT_ANY) {
		error = vsock_alloc_eph_port(cid, &port);
		if (error != 0)
			goto out;
	} else if (vsock_port_in_use(cid, port)) {
		error = EADDRINUSE;
		goto out;
	}

	vpcb->vpcb_bound_cid = cid;
	vpcb->vpcb_local_cid = cid;
	vpcb->vpcb_local_port = port;
	vpcb->vpcb_state = VSOCK_STATE_BOUND;
	vpcb->vpcb_in_bound = true;
	vpcb_ref(vpcb);
	LIST_INSERT_HEAD(&vsock_bound_list, vpcb, vpcb_bound_link);
	error = 0;

out:
	mtx_unlock(&vpcb->vpcb_mtx);
	mtx_unlock(&vsock_tbl_mtx);
	lwkt_replymsg(&msg->lmsg, error);
}

static void
vsock_listen(netmsg_t msg)
{
	struct socket *so = msg->base.nm_so;
	struct vsock_pcb *vpcb = so->so_pcb;
	int error = 0;

	if (vpcb == NULL) {
		lwkt_replymsg(&msg->lmsg, EINVAL);
		return;
	}

	mtx_lock(&vsock_tbl_mtx);
	mtx_lock(&vpcb->vpcb_mtx);
	if (vpcb->vpcb_state != VSOCK_STATE_BOUND &&
	    vpcb->vpcb_state != VSOCK_STATE_LISTENING) {
		so->so_options &= ~SO_ACCEPTCONN;
		error = EINVAL;
	} else {
		vpcb->vpcb_state = VSOCK_STATE_LISTENING;
	}
	mtx_unlock(&vpcb->vpcb_mtx);
	mtx_unlock(&vsock_tbl_mtx);
	lwkt_replymsg(&msg->lmsg, error);
}

static void
vsock_accept(netmsg_t msg)
{
	vsock_getaddr(msg, msg->accept.nm_nam, true);
}

static void
vsock_connect(netmsg_t msg)
{
	struct socket *so = msg->base.nm_so;
	struct vsock_pcb *vpcb = so->so_pcb;
	struct sockaddr_vm svm;
	struct vsock_pkt *req_pkt = NULL;
	uint32_t active_cid, dst_cid, dst_port, src_cid, src_port;
	uint32_t prev_cid = VMADDR_CID_ANY;
	bool is_loopback;
	int error;

	if (vpcb == NULL) {
		lwkt_replymsg(&msg->lmsg, EINVAL);
		return;
	}

	error = vsock_validate_sockaddr(msg->connect.nm_nam, &svm);
	if (error != 0) {
		lwkt_replymsg(&msg->lmsg, error);
		return;
	}
	dst_cid = svm.svm_cid;
	dst_port = svm.svm_port;
	if (dst_port == VMADDR_PORT_ANY) {
		lwkt_replymsg(&msg->lmsg, EINVAL);
		return;
	}

	mtx_lock(&vsock_tbl_mtx);
	mtx_lock(&vpcb->vpcb_mtx);
	active_cid = vsock_local_cid_locked();
	if (dst_cid == VMADDR_CID_LOCAL ||
	    (active_cid != VMADDR_CID_ANY && dst_cid == active_cid)) {
		is_loopback = true;
		src_cid = dst_cid;
	} else if (dst_cid == VMADDR_CID_HOST) {
		if (active_cid == VMADDR_CID_ANY) {
			error = ENODEV;
			goto fail_locked;
		}
		is_loopback = false;
		src_cid = active_cid;
	} else {
		error = ENETUNREACH;
		goto fail_locked;
	}

	if (vpcb->vpcb_state != VSOCK_STATE_CLOSED &&
	    vpcb->vpcb_state != VSOCK_STATE_BOUND) {
		error = (vpcb->vpcb_state == VSOCK_STATE_CONNECTED ||
		    vpcb->vpcb_state == VSOCK_STATE_CONNECTING) ?
		    EISCONN : EINVAL;
		goto fail_locked;
	}

	if (!vpcb->vpcb_in_bound) {
		error = vsock_alloc_eph_port(src_cid, &src_port);
		if (error != 0)
			goto fail_locked;
	} else {
		prev_cid = vpcb->vpcb_local_cid;
		if (prev_cid != VMADDR_CID_ANY && prev_cid != src_cid) {
			error = EADDRNOTAVAIL;
			goto fail_locked;
		}
		src_port = vpcb->vpcb_local_port;
	}

	if (vsock_find_conn_locked(src_cid, src_port, dst_cid, dst_port) != NULL) {
		error = EADDRINUSE;
		goto fail_locked;
	}

	req_pkt = vsock_make_ctrl_pkt(src_cid, src_port, dst_cid, dst_port,
	    VIRTIO_VSOCK_OP_REQUEST, 0, vpcb->vpcb_buf_alloc, 0, M_NOWAIT);
	if (req_pkt == NULL) {
		error = ENOMEM;
		goto fail_locked;
	}

	vpcb->vpcb_local_cid = src_cid;
	vpcb->vpcb_local_port = src_port;
	vpcb->vpcb_peer_cid = dst_cid;
	vpcb->vpcb_peer_port = dst_port;
	vpcb->vpcb_is_loopback = is_loopback;
	vpcb->vpcb_state = VSOCK_STATE_CONNECTING;
	vpcb->vpcb_peer_shutdown = 0;
	vpcb->vpcb_local_shutdown = 0;
	vpcb->vpcb_tx_cnt = 0;
	vpcb->vpcb_rx_total = 0;
	vpcb->vpcb_rx_limit = vpcb->vpcb_buf_alloc;
	vpcb->vpcb_fwd_cnt = 0;
	vpcb->vpcb_last_fwd_cnt = 0;
	vpcb->vpcb_peer_buf_alloc = 0;
	vpcb->vpcb_peer_fwd_cnt = 0;
	vpcb->vpcb_credit_req_sent = false;
	vpcb->vpcb_credit_pending = false;
	vpcb->vpcb_shutdown_pending = false;

	if (!vpcb->vpcb_in_conn) {
		vpcb->vpcb_in_conn = true;
		vpcb_ref(vpcb);
		LIST_INSERT_HEAD(&vsock_conn_list, vpcb, vpcb_conn_link);
	}
	callout_reset(&vpcb->vpcb_timer,
	    tvtohz_high(&vpcb->vpcb_connect_timeout), vsock_timeout, vpcb);
	soclrstate(so, SS_CANTSENDMORE | SS_CANTRCVMORE | SS_ISDISCONNECTED);
	so->so_error = 0;
	soisconnecting(so);
	mtx_unlock(&vpcb->vpcb_mtx);
	mtx_unlock(&vsock_tbl_mtx);

	error = vsock_dispatch_pkt(is_loopback, req_pkt);
	if (error != 0) {
		mtx_lock(&vsock_tbl_mtx);
		mtx_lock(&vpcb->vpcb_mtx);
		if (vpcb->vpcb_state == VSOCK_STATE_CONNECTING) {
			callout_stop(&vpcb->vpcb_timer);
			vsock_unconnect(vpcb);
			soclrstate(so, SS_ISCONNECTING);
		} else if (vpcb->vpcb_state == VSOCK_STATE_CONNECTED) {
			error = 0;
		}
		mtx_unlock(&vpcb->vpcb_mtx);
		mtx_unlock(&vsock_tbl_mtx);
	}

	lwkt_replymsg(&msg->lmsg, error);
	return;

fail_locked:
	mtx_unlock(&vpcb->vpcb_mtx);
	mtx_unlock(&vsock_tbl_mtx);
	lwkt_replymsg(&msg->lmsg, error);
}

static void
vsock_send(netmsg_t msg)
{
	struct socket *so = msg->base.nm_so;
	struct vsock_pcb *vpcb = so->so_pcb;
	struct mbuf *m = msg->send.nm_m;
	struct mbuf *control = msg->send.nm_control;
	int flags = msg->send.nm_flags;
	int error = 0;

	if (control != NULL)
		m_freem(control);

	if (flags & PRUS_OOB) {
		error = EOPNOTSUPP;
		goto drop_m;
	}
	if (vpcb == NULL) {
		error = EINVAL;
		goto drop_m;
	}

	mtx_lock(&vpcb->vpcb_mtx);
	if (vpcb->vpcb_state != VSOCK_STATE_CONNECTED) {
		mtx_unlock(&vpcb->vpcb_mtx);
		error = ENOTCONN;
		goto drop_m;
	}
	if ((vpcb->vpcb_local_shutdown & VIRTIO_VSOCK_SHUTDOWN_SEND) ||
	    (vpcb->vpcb_peer_shutdown & VIRTIO_VSOCK_SHUTDOWN_RCV) ||
	    (so->so_state & SS_CANTSENDMORE)) {
		mtx_unlock(&vpcb->vpcb_mtx);
		error = EPIPE;
		goto drop_m;
	}

	if (m != NULL) {
		lwkt_gettoken(&so->so_snd.ssb_token);
		sbappendstream(&so->so_snd.sb, m);
		lwkt_reltoken(&so->so_snd.ssb_token);
	}
	if (flags & PRUS_EOF) {
		vpcb->vpcb_local_shutdown |= VIRTIO_VSOCK_SHUTDOWN_SEND;
		vpcb->vpcb_shutdown_pending = true;
		socantsendmore(so);
	}

	error = vsock_flush_tx_unlock(vpcb);
	lwkt_replymsg(&msg->lmsg, error);
	return;

drop_m:
	if (m != NULL)
		m_freem(m);
	lwkt_replymsg(&msg->lmsg, error);
}

static void
vsock_rcvd(netmsg_t msg)
{
	struct socket *so = msg->base.nm_so;
	struct vsock_pcb *vpcb = so->so_pcb;
	uint32_t delta;

	if (vpcb == NULL) {
		lwkt_replymsg(&msg->lmsg, EINVAL);
		return;
	}

	mtx_lock(&vpcb->vpcb_mtx);
	lwkt_gettoken(&so->so_rcv.ssb_token);
	/* A smaller window cannot revoke bytes already granted to the peer. */
	delta = vpcb->vpcb_rx_total - vpcb->vpcb_fwd_cnt - so->so_rcv.ssb_cc;
	vpcb->vpcb_fwd_cnt += delta;
	vpcb->vpcb_rx_limit = MAX(vpcb->vpcb_buf_alloc,
	    vpcb->vpcb_rx_limit - MIN(delta, vpcb->vpcb_rx_limit));
	delta = vpcb->vpcb_fwd_cnt - vpcb->vpcb_last_fwd_cnt;
	if (vpcb->vpcb_state == VSOCK_STATE_CONNECTED &&
	    !(vpcb->vpcb_peer_shutdown & VIRTIO_VSOCK_SHUTDOWN_SEND) &&
	    (delta >= vpcb->vpcb_buf_alloc / 4 ||
	     (so->so_rcv.ssb_cc == 0 && delta > 0))) {
		vpcb->vpcb_credit_pending = true;
	}
	lwkt_reltoken(&so->so_rcv.ssb_token);
	vsock_flush_tx_unlock(vpcb);

	lwkt_replymsg(&msg->lmsg, 0);
}

static void
vsock_shutdown(netmsg_t msg)
{
	struct socket *so = msg->base.nm_so;
	struct vsock_pcb *vpcb = so->so_pcb;

	if (vpcb == NULL) {
		lwkt_replymsg(&msg->lmsg, EINVAL);
		return;
	}

	socantsendmore(so);
	mtx_lock(&vpcb->vpcb_mtx);
	vpcb->vpcb_local_shutdown |= VIRTIO_VSOCK_SHUTDOWN_SEND;
	if (so->so_state & SS_CANTRCVMORE)
		vpcb->vpcb_local_shutdown |= VIRTIO_VSOCK_SHUTDOWN_RCV;
	if (vpcb->vpcb_state == VSOCK_STATE_CONNECTED) {
		vpcb->vpcb_shutdown_pending = true;
		vsock_flush_tx_unlock(vpcb);
	} else {
		mtx_unlock(&vpcb->vpcb_mtx);
	}

	lwkt_replymsg(&msg->lmsg, 0);
}

static void
vsock_disconnect(netmsg_t msg)
{
	struct socket *so = msg->base.nm_so;
	struct vsock_pcb *vpcb = so->so_pcb;
	int error = 0;

	if (vpcb == NULL) {
		error = EINVAL;
	} else if ((so->so_options & SO_LINGER) && so->so_linger == 0) {
		vsock_close(vpcb, 0, true);
	} else {
		mtx_lock(&vpcb->vpcb_mtx);
		if (vpcb->vpcb_state == VSOCK_STATE_CONNECTED) {
			soisdisconnecting(so);
			vpcb->vpcb_local_shutdown = VIRTIO_VSOCK_SHUTDOWN_RCV |
			    VIRTIO_VSOCK_SHUTDOWN_SEND;
			vpcb->vpcb_shutdown_pending = true;
			error = vsock_flush_tx_unlock(vpcb);
		} else {
			mtx_unlock(&vpcb->vpcb_mtx);
			vsock_close(vpcb, 0, true);
		}
	}
	lwkt_replymsg(&msg->lmsg, error);
}

static void
vsock_detach_common(struct socket *so, int abort_err)
{
	struct vsock_pcb *vpcb;

	/* The last close and a deferred abort must not both drop the PCB. */
	mtx_lock(&vsock_tbl_mtx);
	vpcb = so->so_pcb;
	so->so_pcb = NULL;
	mtx_unlock(&vsock_tbl_mtx);
	if (vpcb == NULL)
		return;

	callout_cancel(&vpcb->vpcb_timer);
	vsock_close(vpcb, abort_err, true);
	mtx_lock(&vsock_tbl_mtx);
	mtx_lock(&vpcb->vpcb_mtx);
	vpcb->vpcb_state = VSOCK_STATE_CLOSED;
	vpcb->vpcb_so = NULL;
	vsock_table_remove_locked(vpcb);
	mtx_unlock(&vpcb->vpcb_mtx);
	mtx_unlock(&vsock_tbl_mtx);
	sofree(so);
	vpcb_drop(vpcb);
}

/* Complete the EJUSTRETURN contract outside the timer callback. */
static void
vsock_close_task(void *arg, int pending)
{
	struct socket *so = arg;

	vsock_detach_common(so, 0);
	sodiscard(so);
	sofree(so);
}

static void
vsock_detach(netmsg_t msg)
{
	struct socket *so = msg->base.nm_so;
	struct vsock_pcb *vpcb = so->so_pcb;

	/* soclose already waited for a requested SO_LINGER interval. */
	if (vpcb != NULL && !(so->so_options & SO_LINGER)) {
		mtx_lock(&vpcb->vpcb_mtx);
		if (vpcb->vpcb_state == VSOCK_STATE_CONNECTED &&
		    (so->so_state & SS_ISDISCONNECTING)) {
			vpcb->vpcb_detach_pending = true;
			callout_reset(&vpcb->vpcb_timer, 5 * hz,
			    vsock_timeout, vpcb);
			mtx_unlock(&vpcb->vpcb_mtx);
			lwkt_replymsg(&msg->lmsg, EJUSTRETURN);
			return;
		}
		mtx_unlock(&vpcb->vpcb_mtx);
	}
	vsock_detach_common(so, 0);
	lwkt_replymsg(&msg->lmsg, 0);
}

static void
vsock_abort(netmsg_t msg)
{
	vsock_detach_common(msg->base.nm_so, ECONNABORTED);
	lwkt_replymsg(&msg->lmsg, 0);
}

static void
vsock_sockaddr(netmsg_t msg)
{
	vsock_getaddr(msg, msg->sockaddr.nm_nam, false);
}

static void
vsock_peeraddr(netmsg_t msg)
{
	vsock_getaddr(msg, msg->peeraddr.nm_nam, true);
}

static void
vsock_control(netmsg_t msg)
{
	struct vsock_pcb *vpcb = msg->base.nm_so->so_pcb;
	int error = ENOTTY;

	if (vpcb == NULL) {
		lwkt_replymsg(&msg->lmsg, EINVAL);
		return;
	}

	if (msg->control.nm_cmd == IOCTL_VM_SOCKETS_GET_LOCAL_CID) {
		*(uint32_t *)msg->control.nm_data = vsock_get_local_cid();
		error = 0;
	}

	lwkt_replymsg(&msg->lmsg, error);
}

/* Keep the advertised window backed by real socket buffer space. */
static int
vsock_buffer_option(struct vsock_pcb *vpcb, struct sockopt *sopt)
{
	struct socket *so = vpcb->vpcb_so;
	struct rlimit *rl = NULL;
	uint32_t low, high;
	uint64_t value;
	int error;

	low = vpcb->vpcb_buf_min;
	high = vpcb->vpcb_buf_max;
	if (sopt->sopt_dir == SOPT_GET) {
		switch (sopt->sopt_name) {
		case SO_VM_SOCKETS_BUFFER_SIZE:
			value = vpcb->vpcb_buf_alloc;
			break;
		case SO_VM_SOCKETS_BUFFER_MIN_SIZE:
			value = low;
			break;
		case SO_VM_SOCKETS_BUFFER_MAX_SIZE:
			value = high;
			break;
		default:
			return (ENOPROTOOPT);
		}
		soopt_from_kbuf(sopt, &value, sizeof(value));
		return (0);
	}
	error = soopt_to_kbuf(sopt, &value, sizeof(value), sizeof(value));
	if (error)
		return (error);
	switch (sopt->sopt_name) {
	case SO_VM_SOCKETS_BUFFER_MIN_SIZE:
		if (value == 0 || value > VSOCK_MAX_BUF_SIZE || value > high)
			return (EINVAL);
		low = value;
		value = vpcb->vpcb_buf_alloc;
		break;
	case SO_VM_SOCKETS_BUFFER_MAX_SIZE:
		if (value > VSOCK_MAX_BUF_SIZE * 4 || value < low)
			return (EINVAL);
		high = value;
		value = vpcb->vpcb_buf_alloc;
		break;
	case SO_VM_SOCKETS_BUFFER_SIZE:
		break;
	default:
		return (ENOPROTOOPT);
	}
	value = MAX(low, MIN(value, high));
	if (value != vpcb->vpcb_buf_alloc ||
	    (sopt->sopt_name == SO_VM_SOCKETS_BUFFER_SIZE &&
	    value != so->so_snd.ssb_hiwat)) {
		u_long old = so->so_snd.ssb_hiwat;

		if (sopt->sopt_td && sopt->sopt_td->td_proc)
			rl = &sopt->sopt_td->td_proc->p_rlimit[RLIMIT_SBSIZE];
		if (!ssb_reserve(&so->so_snd, value, so, rl))
			return (ENOBUFS);
		if (!ssb_reserve(&so->so_rcv, value, so, rl)) {
			ssb_reserve(&so->so_snd, old, so, NULL);
			return (ENOBUFS);
		}
		vpcb->vpcb_buf_alloc = so->so_rcv.ssb_hiwat;
		if (vpcb->vpcb_state == VSOCK_STATE_CONNECTED)
			vpcb->vpcb_credit_pending = true;
	}
	vpcb->vpcb_buf_min = low;
	vpcb->vpcb_buf_max = high;
	return (0);
}

void
vsock_ctloutput(netmsg_t msg)
{
	struct vsock_pcb *vpcb = msg->base.nm_so->so_pcb;
	struct sockopt *sopt = msg->ctloutput.nm_sopt;
	struct timeval tv;
	int error = 0;

	if (vpcb == NULL) {
		lwkt_replymsg(&msg->lmsg, EINVAL);
		return;
	}
	mtx_lock(&vpcb->vpcb_mtx);
	if (sopt->sopt_level == SOL_SOCKET && sopt->sopt_dir == SOPT_SET &&
	    sopt->sopt_name == SO_RCVBUF) {
		vpcb->vpcb_buf_alloc = MIN(msg->base.nm_so->so_rcv.ssb_hiwat,
		    vpcb->vpcb_buf_max);
		if (vpcb->vpcb_state == VSOCK_STATE_CONNECTED)
			vpcb->vpcb_credit_pending = true;
	} else if (sopt->sopt_level != SOL_VSOCK) {
		error = ENOPROTOOPT;
	} else if (sopt->sopt_name != SO_VM_SOCKETS_CONNECT_TIMEOUT) {
		error = vsock_buffer_option(vpcb, sopt);
	} else if (sopt->sopt_dir == SOPT_GET) {
		soopt_from_kbuf(sopt, &vpcb->vpcb_connect_timeout, sizeof(tv));
	} else {
		error = soopt_to_kbuf(sopt, &tv, sizeof(tv), sizeof(tv));
		if (!error) {
			if (tv.tv_sec < 0 || tv.tv_usec < 0 ||
			    tv.tv_usec >= 1000000)
				error = EINVAL;
			else
				vpcb->vpcb_connect_timeout = tv;
		}
	}
	vpcb->vpcb_rx_limit = MAX(vpcb->vpcb_rx_limit, vpcb->vpcb_buf_alloc);
	if (!error && sopt->sopt_dir == SOPT_SET &&
	    vpcb->vpcb_credit_pending)
		vsock_flush_tx_unlock(vpcb);
	else
		mtx_unlock(&vpcb->vpcb_mtx);
	lwkt_replymsg(&msg->lmsg, error);
}

static void
vsock_rx_listen(struct vsock_pkt *pkt, bool is_loopback)
{
	struct vsock_pcb *child_vpcb;
	struct socket *head_so, *child_so;
	struct vsock_pkt *resp;
	uint32_t local_cid = (uint32_t)pkt->dst_cid;
	uint32_t peer_cid = (uint32_t)pkt->src_cid;
	uint32_t child_buf;

	head_so = vsock_find_listening(local_cid, pkt->dst_port);
	if (head_so == NULL)
		goto reject;
	if (!(head_so->so_options & SO_ACCEPTCONN) ||
	    (head_so->so_state & SS_NOFDREF))
		goto drop;

	child_so = sonewconn_faddr(head_so, 0, NULL, TRUE);
	if (child_so == NULL)
		goto drop;

	mtx_lock(&vsock_tbl_mtx);
	child_vpcb = child_so->so_pcb;
	if (child_vpcb == NULL)
		goto abort;
	mtx_lock(&child_vpcb->vpcb_mtx);
	if (child_vpcb->vpcb_so != child_so ||
	    (!is_loopback && local_cid != vsock_local_cid_locked()) ||
	    vsock_find_conn_locked(local_cid, pkt->dst_port,
	    peer_cid, pkt->src_port) != NULL) {
		mtx_unlock(&child_vpcb->vpcb_mtx);
		goto abort;
	}

	child_vpcb->vpcb_local_cid = local_cid;
	child_vpcb->vpcb_local_port = pkt->dst_port;
	child_vpcb->vpcb_peer_cid = peer_cid;
	child_vpcb->vpcb_peer_port = pkt->src_port;
	child_vpcb->vpcb_is_loopback = is_loopback;
	child_vpcb->vpcb_state = VSOCK_STATE_CONNECTED;
	child_vpcb->vpcb_peer_buf_alloc = pkt->buf_alloc;
	child_vpcb->vpcb_peer_fwd_cnt = pkt->fwd_cnt;
	child_vpcb->vpcb_accepted = true;
	child_vpcb->vpcb_rx_limit = child_vpcb->vpcb_buf_alloc;
	child_vpcb->vpcb_in_conn = true;
	vpcb_ref(child_vpcb);
	LIST_INSERT_HEAD(&vsock_conn_list, child_vpcb, vpcb_conn_link);
	child_buf = child_vpcb->vpcb_buf_alloc;
	mtx_unlock(&child_vpcb->vpcb_mtx);
	mtx_unlock(&vsock_tbl_mtx);

	/* The peer must see RESPONSE before an accepted socket can write. */
	resp = vsock_make_ctrl_pkt(local_cid, pkt->dst_port,
	    peer_cid, pkt->src_port, VIRTIO_VSOCK_OP_RESPONSE, 0,
	    child_buf, 0, M_WAITOK);
	if (vsock_dispatch_pkt(is_loopback, resp) == 0)
		soisconnected(child_so);
	else
		soabort_async(child_so, FALSE);
	sofree(child_so);
	sofree(head_so);
	return;

abort:
	mtx_unlock(&vsock_tbl_mtx);
	soabort_async(child_so, FALSE);
	sofree(child_so);
drop:
	sofree(head_so);
reject:
	vsock_send_rst_reply(pkt, is_loopback);
}

void
vsock_core_rx(struct vsock_pkt *pkt, bool is_loopback)
{
	struct vsock_pcb *vpcb;
	struct socket *so = NULL;
	bool credit_grew, send_rst = false;

	if (pkt == NULL || pkt->type != VIRTIO_VSOCK_TYPE_STREAM ||
	    pkt->op < VIRTIO_VSOCK_OP_REQUEST ||
	    pkt->op > VIRTIO_VSOCK_OP_CREDIT_REQUEST ||
	    (pkt->op != VIRTIO_VSOCK_OP_RW && pkt->len != 0))
		return;
	if (pkt->src_cid >= VMADDR_CID_ANY || pkt->dst_cid >= VMADDR_CID_ANY ||
	    pkt->src_port == VMADDR_PORT_ANY || pkt->dst_port == VMADDR_PORT_ANY)
		return;
	if (is_loopback) {
		if (pkt->src_cid != pkt->dst_cid)
			return;
	} else if (pkt->src_cid != VMADDR_CID_HOST ||
	    pkt->dst_cid != vsock_get_local_cid()) {
		return;
	}

	vpcb = vsock_find_connected((uint32_t)pkt->dst_cid, pkt->dst_port,
	    (uint32_t)pkt->src_cid, pkt->src_port);
	if (vpcb == NULL) {
		if (pkt->op == VIRTIO_VSOCK_OP_REQUEST)
			vsock_rx_listen(pkt, is_loopback);
		else
			vsock_send_rst_reply(pkt, is_loopback);
		return;
	}

	mtx_lock(&vpcb->vpcb_mtx);
	if (vpcb->vpcb_is_loopback != is_loopback) {
		mtx_unlock(&vpcb->vpcb_mtx);
		vpcb_drop(vpcb);
		return;
	}
	if (pkt->op == VIRTIO_VSOCK_OP_RST) {
		int error = ECONNRESET;

		if (vpcb->vpcb_state == VSOCK_STATE_CONNECTING)
			error = ECONNREFUSED;
		else if (vpcb->vpcb_peer_shutdown & VIRTIO_VSOCK_SHUTDOWN_SEND)
			error = 0;
		mtx_unlock(&vpcb->vpcb_mtx);
		vsock_close(vpcb, error, false);
		vpcb_drop(vpcb);
		return;
	}

	so = vpcb->vpcb_so;
	if (so == NULL) {
		send_rst = true;
		goto unlock;
	}
	soreference(so);

	credit_grew = (pkt->buf_alloc != vpcb->vpcb_peer_buf_alloc) ||
	    (pkt->fwd_cnt != vpcb->vpcb_peer_fwd_cnt);
	vpcb->vpcb_peer_buf_alloc = pkt->buf_alloc;
	vpcb->vpcb_peer_fwd_cnt = pkt->fwd_cnt;
	if (credit_grew && vpcb_tx_credit(vpcb) > 0)
		vpcb->vpcb_credit_req_sent = false;

	switch (pkt->op) {
	case VIRTIO_VSOCK_OP_RESPONSE:
		if (vpcb->vpcb_state == VSOCK_STATE_CONNECTING) {
			vpcb->vpcb_state = VSOCK_STATE_CONNECTED;
			mtx_unlock(&vpcb->vpcb_mtx);
			callout_stop(&vpcb->vpcb_timer);
			soisconnected(so);
			goto out;
		}
		break;

	case VIRTIO_VSOCK_OP_RW:
		if (vpcb->vpcb_state != VSOCK_STATE_CONNECTED ||
		    (vpcb->vpcb_peer_shutdown & VIRTIO_VSOCK_SHUTDOWN_SEND)) {
			send_rst = true;
			break;
		}
		if ((vpcb->vpcb_local_shutdown & VIRTIO_VSOCK_SHUTDOWN_RCV) ||
		    (so->so_state & SS_CANTRCVMORE)) {
			/* Half-closed receive side: notify peer, keep TX intact. */
			if (!(vpcb->vpcb_local_shutdown & VIRTIO_VSOCK_SHUTDOWN_RCV)) {
				vpcb->vpcb_local_shutdown |= VIRTIO_VSOCK_SHUTDOWN_RCV;
				vpcb->vpcb_shutdown_pending = true;
				goto flush;
			}
			break;
		}
		lwkt_gettoken(&so->so_rcv.ssb_token);
		if ((uint32_t)so->so_rcv.ssb_cc > vpcb->vpcb_rx_limit ||
		    pkt->len > vpcb->vpcb_rx_limit - (uint32_t)so->so_rcv.ssb_cc) {
			lwkt_reltoken(&so->so_rcv.ssb_token);
			send_rst = true;
			break;
		}
		if (pkt->data != NULL && pkt->len > 0) {
			sbappendstream(&so->so_rcv.sb, pkt->data);
			pkt->data = NULL;
			vpcb->vpcb_rx_total += pkt->len;
			sorwakeup(so);
		}
		lwkt_reltoken(&so->so_rcv.ssb_token);
		if (credit_grew)
			goto flush;
		break;

	case VIRTIO_VSOCK_OP_CREDIT_REQUEST:
		vpcb->vpcb_credit_pending = true;
		/* FALLTHROUGH */
	case VIRTIO_VSOCK_OP_CREDIT_UPDATE:
		goto flush;

	case VIRTIO_VSOCK_OP_SHUTDOWN: {
		uint32_t flags = pkt->flags &
		    (VIRTIO_VSOCK_SHUTDOWN_RCV | VIRTIO_VSOCK_SHUTDOWN_SEND);

		vpcb->vpcb_peer_shutdown |= (int)flags;
		mtx_unlock(&vpcb->vpcb_mtx);
		if (flags & VIRTIO_VSOCK_SHUTDOWN_SEND)
			socantrcvmore(so);
		if (flags & VIRTIO_VSOCK_SHUTDOWN_RCV)
			socantsendmore(so);
		mtx_lock(&vpcb->vpcb_mtx);
		goto flush;
	}
	}
unlock:
	mtx_unlock(&vpcb->vpcb_mtx);
	goto out;
flush:
	vsock_flush_tx_unlock(vpcb);
out:
	if (send_rst)
		vsock_close(vpcb, ECONNRESET, true);
	if (so != NULL)
		sofree(so);
	vpcb_drop(vpcb);
}

void
vsock_core_tx_error(const struct vsock_pkt *pkt, int error)
{
	struct vsock_pcb *p;

	p = vsock_find_connected(pkt->src_cid, pkt->src_port,
	    pkt->dst_cid, pkt->dst_port);
	if (p != NULL) {
		vsock_close(p, error, false);
		vpcb_drop(p);
	}
}

void
vsock_core_transport_reset(void)
{
	struct vsock_pcb *p;

	for (;;) {
		mtx_lock(&vsock_tbl_mtx);
		LIST_FOREACH(p, &vsock_conn_list, vpcb_conn_link) {
			if (!p->vpcb_is_loopback)
				break;
		}
		if (p != NULL)
			vpcb_ref(p);
		mtx_unlock(&vsock_tbl_mtx);
		if (p == NULL)
			break;
		vsock_close(p, ECONNRESET, false);
		vpcb_drop(p);
	}
}

struct pr_usrreqs vsock_usrreqs = {
	.pru_abort = vsock_abort,
	.pru_accept = vsock_accept,
	.pru_attach = vsock_attach,
	.pru_bind = vsock_bind,
	.pru_connect = vsock_connect,
	.pru_control = vsock_control,
	.pru_detach = vsock_detach,
	.pru_disconnect = vsock_disconnect,
	.pru_listen = vsock_listen,
	.pru_peeraddr = vsock_peeraddr,
	.pru_rcvd = vsock_rcvd,
	.pru_send = vsock_send,
	.pru_sense = pru_sense_null,
	.pru_shutdown = vsock_shutdown,
	.pru_sockaddr = vsock_sockaddr,
	.pru_sosend = sosend,
	.pru_soreceive = soreceive,
};
