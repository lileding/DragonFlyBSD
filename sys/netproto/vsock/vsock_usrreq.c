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
#include <sys/malloc.h>
#include <sys/mbuf.h>
#include <sys/mutex2.h>
#include <sys/protosw.h>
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

STAILQ_HEAD(vsock_pktq, vsock_pkt);

static uint32_t vsock_next_eph_port = VSOCK_MIN_EPH_PORT;

static void	vsock_connect_timeout(void *arg);

static __inline void
vpcb_ref(struct vsock_pcb *vpcb)
{
	refcount_acquire(&vpcb->vpcb_refcnt);
}

static __inline void
vpcb_drop(struct vsock_pcb *vpcb)
{
	if (refcount_release(&vpcb->vpcb_refcnt)) {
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

static int
vsock_dispatch_pkt(bool is_loopback, struct vsock_pkt *pkt)
{
	if (pkt == NULL)
		return (ENOMEM);
	if (is_loopback)
		return (vsock_loopback_send(pkt));
	return (vsock_transport_send(pkt));
}

static void
vsock_dispatch_queue(bool is_loopback, struct vsock_pktq *q)
{
	struct vsock_pkt *pkt;

	while ((pkt = STAILQ_FIRST(q)) != NULL) {
		STAILQ_REMOVE_HEAD(q, link);
		vsock_dispatch_pkt(is_loopback, pkt);
	}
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
	pkt->len = 0;
	pkt->data = NULL;
	return (pkt);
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

static struct sockaddr *
vsock_dup_sockaddr(uint32_t cid, uint32_t port)
{
	struct sockaddr_vm svm;

	bzero(&svm, sizeof(svm));
	svm.svm_len = sizeof(svm);
	svm.svm_family = AF_VSOCK;
	svm.svm_cid = cid;
	svm.svm_port = port;
	return (dup_sockaddr((const struct sockaddr *)&svm));
}

static int
vsock_validate_sockaddr(const struct sockaddr *sa, struct sockaddr_vm *out)
{
	const struct sockaddr_vm *svm;

	if (sa == NULL)
		return (EINVAL);
	if (sa->sa_len != sizeof(struct sockaddr_vm))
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
vsock_table_remove_locked(struct vsock_pcb *vpcb)
{
	KKASSERT(mtx_owned(&vsock_tbl_mtx));
	if (vpcb->vpcb_in_bound) {
		LIST_REMOVE(vpcb, vpcb_bound_link);
		vpcb->vpcb_in_bound = false;
		vpcb_drop(vpcb);
	}
	if (vpcb->vpcb_in_conn) {
		LIST_REMOVE(vpcb, vpcb_conn_link);
		vpcb->vpcb_in_conn = false;
		vpcb_drop(vpcb);
	}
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
		if (p->vpcb_local_port == port &&
		    (cid == VMADDR_CID_ANY || p->vpcb_local_cid == cid))
			return (true);
	}
	return (false);
}

static int
vsock_alloc_eph_port(uint32_t cid, uint32_t *portp)
{
	uint32_t start = vsock_next_eph_port;
	uint32_t port = start;

	do {
		if (!vsock_port_in_use(cid, port)) {
			*portp = port;
			vsock_next_eph_port = (port >= VSOCK_MAX_EPH_PORT) ?
			    VSOCK_MIN_EPH_PORT : port + 1;
			return (0);
		}
		port = (port >= VSOCK_MAX_EPH_PORT) ?
		    VSOCK_MIN_EPH_PORT : port + 1;
	} while (port != start);

	return (EADDRINUSE);
}

static struct vsock_pcb *
vsock_find_connected(uint32_t local_cid, uint32_t local_port,
    uint32_t peer_cid, uint32_t peer_port)
{
	struct vsock_pcb *p;

	mtx_lock(&vsock_tbl_mtx);
	LIST_FOREACH(p, &vsock_conn_list, vpcb_conn_link) {
		if (p->vpcb_local_cid == local_cid &&
		    p->vpcb_local_port == local_port &&
		    p->vpcb_peer_cid == peer_cid &&
		    p->vpcb_peer_port == peer_port) {
			vpcb_ref(p);
			mtx_unlock(&vsock_tbl_mtx);
			return (p);
		}
	}
	mtx_unlock(&vsock_tbl_mtx);
	return (NULL);
}

static struct vsock_pcb *
vsock_find_listening(uint32_t local_cid, uint32_t local_port)
{
	struct vsock_pcb *p, *wildcard = NULL;

	mtx_lock(&vsock_tbl_mtx);
	LIST_FOREACH(p, &vsock_bound_list, vpcb_bound_link) {
		if (p->vpcb_state != VSOCK_STATE_LISTENING ||
		    p->vpcb_local_port != local_port)
			continue;
		if (p->vpcb_local_cid == local_cid) {
			vpcb_ref(p);
			mtx_unlock(&vsock_tbl_mtx);
			return (p);
		}
		if (p->vpcb_local_cid == VMADDR_CID_ANY && wildcard == NULL)
			wildcard = p;
	}
	if (wildcard != NULL)
		vpcb_ref(wildcard);
	mtx_unlock(&vsock_tbl_mtx);
	return (wildcard);
}

bool
vsock_has_active_remote(void)
{
	struct vsock_pcb *p;

	LIST_FOREACH(p, &vsock_conn_list, vpcb_conn_link) {
		if (!p->vpcb_is_loopback &&
		    (p->vpcb_state == VSOCK_STATE_CONNECTING ||
		     p->vpcb_state == VSOCK_STATE_CONNECTED ||
		     p->vpcb_state == VSOCK_STATE_CLOSING))
			return (true);
	}
	LIST_FOREACH(p, &vsock_bound_list, vpcb_bound_link) {
		if (p->vpcb_local_cid != VMADDR_CID_ANY &&
		    p->vpcb_local_cid != VMADDR_CID_LOCAL)
			return (true);
	}
	return (false);
}

/*
 * Collect TX packets from so->so_snd while obeying peer flow-control credits.
 * Caller holds vpcb_mtx (and NOT ssb_token).  Drops vpcb_mtx before dispatching.
 */
static void
vsock_flush_tx_unlock(struct vsock_pcb *vpcb)
{
	struct vsock_pktq pkts;
	struct socket *so = vpcb->vpcb_so;
	bool is_loopback = vpcb->vpcb_is_loopback;
	bool did_drop = false;

	STAILQ_INIT(&pkts);
	if (so == NULL) {
		mtx_unlock(&vpcb->vpcb_mtx);
		return;
	}

	lwkt_gettoken(&so->so_snd.ssb_token);
	while (vpcb->vpcb_state == VSOCK_STATE_CONNECTED &&
	    !(vpcb->vpcb_peer_shutdown & VIRTIO_VSOCK_SHUTDOWN_RCV) &&
	    so->so_snd.ssb_cc > 0) {
		struct vsock_pkt *pkt;
		struct mbuf *m;
		uint32_t credit, chunk;

		credit = vpcb_tx_credit(vpcb);
		if (credit == 0) {
			if (!vpcb->vpcb_credit_req_sent) {
				pkt = vsock_make_ctrl_pkt(
				    vpcb->vpcb_local_cid, vpcb->vpcb_local_port,
				    vpcb->vpcb_peer_cid, vpcb->vpcb_peer_port,
				    VIRTIO_VSOCK_OP_CREDIT_REQUEST, 0,
				    vpcb->vpcb_buf_alloc, vpcb->vpcb_fwd_cnt,
				    M_NOWAIT);
				if (pkt != NULL) {
					vpcb->vpcb_credit_req_sent = true;
					STAILQ_INSERT_TAIL(&pkts, pkt, link);
				}
			}
			break;
		}

		chunk = szmin((uint32_t)so->so_snd.ssb_cc, credit);
		if (chunk > VSOCK_MAX_PKT_PAYLOAD)
			chunk = VSOCK_MAX_PKT_PAYLOAD;

		m = m_copym(so->so_snd.sb.sb_mb, 0, chunk, M_NOWAIT);
		if (m == NULL)
			break;
		pkt = vsock_pkt_alloc(M_NOWAIT);
		if (pkt == NULL) {
			m_freem(m);
			break;
		}

		sbdrop(&so->so_snd.sb, chunk);
		did_drop = true;
		vpcb->vpcb_tx_cnt += chunk;
		vpcb->vpcb_last_fwd_cnt = vpcb->vpcb_fwd_cnt;

		pkt->src_cid = vpcb->vpcb_local_cid;
		pkt->dst_cid = vpcb->vpcb_peer_cid;
		pkt->src_port = vpcb->vpcb_local_port;
		pkt->dst_port = vpcb->vpcb_peer_port;
		pkt->len = chunk;
		pkt->type = VIRTIO_VSOCK_TYPE_STREAM;
		pkt->op = VIRTIO_VSOCK_OP_RW;
		pkt->buf_alloc = vpcb->vpcb_buf_alloc;
		pkt->fwd_cnt = vpcb->vpcb_fwd_cnt;
		pkt->data = m;
		STAILQ_INSERT_TAIL(&pkts, pkt, link);
	}

	if (vpcb->vpcb_shutdown_pending && so->so_snd.ssb_cc == 0 &&
	    vpcb->vpcb_state == VSOCK_STATE_CONNECTED) {
		struct vsock_pkt *pkt;

		pkt = vsock_make_ctrl_pkt(
		    vpcb->vpcb_local_cid, vpcb->vpcb_local_port,
		    vpcb->vpcb_peer_cid, vpcb->vpcb_peer_port,
		    VIRTIO_VSOCK_OP_SHUTDOWN, VIRTIO_VSOCK_SHUTDOWN_SEND,
		    vpcb->vpcb_buf_alloc, vpcb->vpcb_fwd_cnt, M_NOWAIT);
		if (pkt != NULL) {
			vpcb->vpcb_shutdown_pending = false;
			STAILQ_INSERT_TAIL(&pkts, pkt, link);
		}
	}
	lwkt_reltoken(&so->so_snd.ssb_token);

	if (did_drop)
		sowwakeup(so);

	mtx_unlock(&vpcb->vpcb_mtx);
	vsock_dispatch_queue(is_loopback, &pkts);
}

static void
vsock_connect_timeout(void *arg)
{
	struct vsock_pcb *vpcb = arg;
	struct socket *so;
	struct vsock_pkt *rst = NULL;
	bool is_loopback;

	mtx_lock(&vpcb->vpcb_mtx);
	if (!vpcb->vpcb_timer_armed) {
		mtx_unlock(&vpcb->vpcb_mtx);
		vpcb_drop(vpcb);
		return;
	}
	vpcb->vpcb_timer_armed = false;

	if (vpcb->vpcb_state != VSOCK_STATE_CONNECTING ||
	    vpcb->vpcb_so == NULL) {
		mtx_unlock(&vpcb->vpcb_mtx);
		vpcb_drop(vpcb);
		return;
	}

	vpcb->vpcb_state = VSOCK_STATE_CLOSED;
	is_loopback = vpcb->vpcb_is_loopback;
	so = vpcb->vpcb_so;
	soreference(so);

	if (!vpcb->vpcb_rst_sent) {
		rst = vsock_make_ctrl_pkt(
		    vpcb->vpcb_local_cid, vpcb->vpcb_local_port,
		    vpcb->vpcb_peer_cid, vpcb->vpcb_peer_port,
		    VIRTIO_VSOCK_OP_RST, 0, 0, 0, M_NOWAIT);
		if (rst != NULL)
			vpcb->vpcb_rst_sent = true;
	}
	mtx_unlock(&vpcb->vpcb_mtx);

	mtx_lock(&vsock_tbl_mtx);
	if (vpcb->vpcb_in_conn) {
		LIST_REMOVE(vpcb, vpcb_conn_link);
		vpcb->vpcb_in_conn = false;
		vpcb_drop(vpcb);
	}
	mtx_unlock(&vsock_tbl_mtx);

	so->so_error = ETIMEDOUT;
	soisdisconnected(so);
	sofree(so);

	if (rst != NULL)
		vsock_dispatch_pkt(is_loopback, rst);

	vpcb_drop(vpcb);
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
	callout_init_mp(&vpcb->vpcb_connect_timer);

	vpcb->vpcb_so = so;
	vpcb->vpcb_local_cid = VMADDR_CID_ANY;
	vpcb->vpcb_local_port = VMADDR_PORT_ANY;
	vpcb->vpcb_peer_cid = VMADDR_CID_ANY;
	vpcb->vpcb_peer_port = VMADDR_PORT_ANY;
	vpcb->vpcb_state = VSOCK_STATE_CLOSED;
	vpcb->vpcb_buf_alloc = (uint32_t)so->so_rcv.ssb_hiwat;
	vpcb->vpcb_buf_min = VSOCK_MIN_BUF_SIZE;
	vpcb->vpcb_buf_max = VSOCK_MAX_BUF_SIZE;
	vpcb->vpcb_connect_timeout_ms = VSOCK_DEFAULT_CONN_TIMEO_MS;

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
	uint32_t cid, port, active_cid;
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
	active_cid = vsock_get_local_cid();

	if (cid != VMADDR_CID_ANY && cid != VMADDR_CID_LOCAL &&
	    (active_cid == VMADDR_CID_ANY || cid != active_cid)) {
		lwkt_replymsg(&msg->lmsg, EADDRNOTAVAIL);
		return;
	}

	if (port != VMADDR_PORT_ANY && port < VSOCK_MIN_EPH_PORT) {
		error = caps_priv_check_td(msg->bind.nm_td,
		    SYSCAP_NONET_RESPORT);
		if (error != 0) {
			lwkt_replymsg(&msg->lmsg, error);
			return;
		}
	}

	mtx_lock(&vsock_tbl_mtx);
	mtx_lock(&vpcb->vpcb_mtx);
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

	mtx_lock(&vpcb->vpcb_mtx);
	if (vpcb->vpcb_state != VSOCK_STATE_BOUND &&
	    vpcb->vpcb_state != VSOCK_STATE_LISTENING) {
		error = EINVAL;
	} else {
		vpcb->vpcb_state = VSOCK_STATE_LISTENING;
	}
	mtx_unlock(&vpcb->vpcb_mtx);
	lwkt_replymsg(&msg->lmsg, error);
}

static void
vsock_accept(netmsg_t msg)
{
	struct socket *so = msg->base.nm_so;
	struct vsock_pcb *vpcb = so->so_pcb;
	uint32_t cid, port;

	if (vpcb == NULL) {
		lwkt_replymsg(&msg->lmsg, EINVAL);
		return;
	}

	mtx_lock(&vpcb->vpcb_mtx);
	cid = vpcb->vpcb_peer_cid;
	port = vpcb->vpcb_peer_port;
	mtx_unlock(&vpcb->vpcb_mtx);

	*msg->accept.nm_nam = vsock_dup_sockaddr(cid, port);
	lwkt_replymsg(&msg->lmsg, 0);
}

static void
vsock_connect(netmsg_t msg)
{
	struct socket *so = msg->base.nm_so;
	struct vsock_pcb *vpcb = so->so_pcb;
	struct sockaddr_vm svm;
	struct vsock_pkt *req_pkt = NULL;
	uint32_t active_cid, dst_cid, dst_port, src_cid, src_port;
	uint32_t buf_alloc, timeout_ms;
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

	active_cid = vsock_get_local_cid();
	if (dst_cid == VMADDR_CID_LOCAL ||
	    (active_cid != VMADDR_CID_ANY && dst_cid == active_cid)) {
		is_loopback = true;
		src_cid = dst_cid;
	} else if (dst_cid == VMADDR_CID_HOST) {
		if (active_cid == VMADDR_CID_ANY) {
			lwkt_replymsg(&msg->lmsg, ENODEV);
			return;
		}
		is_loopback = false;
		src_cid = active_cid;
	} else {
		lwkt_replymsg(&msg->lmsg, ENETUNREACH);
		return;
	}

	mtx_lock(&vsock_tbl_mtx);
	mtx_lock(&vpcb->vpcb_mtx);
	if (vpcb->vpcb_state != VSOCK_STATE_CLOSED &&
	    vpcb->vpcb_state != VSOCK_STATE_BOUND) {
		error = (vpcb->vpcb_state == VSOCK_STATE_CONNECTED ||
		    vpcb->vpcb_state == VSOCK_STATE_CONNECTING) ?
		    EISCONN : EINVAL;
		mtx_unlock(&vpcb->vpcb_mtx);
		mtx_unlock(&vsock_tbl_mtx);
		lwkt_replymsg(&msg->lmsg, error);
		return;
	}

	if (vpcb->vpcb_state == VSOCK_STATE_CLOSED) {
		error = vsock_alloc_eph_port(src_cid, &src_port);
		if (error != 0) {
			mtx_unlock(&vpcb->vpcb_mtx);
			mtx_unlock(&vsock_tbl_mtx);
			lwkt_replymsg(&msg->lmsg, error);
			return;
		}
	} else {
		src_port = vpcb->vpcb_local_port;
	}

	/* Reject duplicate 4-tuple. */
	{
		struct vsock_pcb *dup;

		LIST_FOREACH(dup, &vsock_conn_list, vpcb_conn_link) {
			if (dup->vpcb_local_cid == src_cid &&
			    dup->vpcb_local_port == src_port &&
			    dup->vpcb_peer_cid == dst_cid &&
			    dup->vpcb_peer_port == dst_port) {
				mtx_unlock(&vpcb->vpcb_mtx);
				mtx_unlock(&vsock_tbl_mtx);
				lwkt_replymsg(&msg->lmsg, EADDRINUSE);
				return;
			}
		}
	}

	req_pkt = vsock_make_ctrl_pkt(src_cid, src_port, dst_cid, dst_port,
	    VIRTIO_VSOCK_OP_REQUEST, 0, vpcb->vpcb_buf_alloc, 0, M_NOWAIT);
	if (req_pkt == NULL) {
		mtx_unlock(&vpcb->vpcb_mtx);
		mtx_unlock(&vsock_tbl_mtx);
		lwkt_replymsg(&msg->lmsg, ENOMEM);
		return;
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
	vpcb->vpcb_fwd_cnt = 0;
	vpcb->vpcb_last_fwd_cnt = 0;
	vpcb->vpcb_peer_buf_alloc = 0;
	vpcb->vpcb_peer_fwd_cnt = 0;
	vpcb->vpcb_rst_sent = false;
	vpcb->vpcb_shutdown_pending = false;
	buf_alloc = vpcb->vpcb_buf_alloc;
	timeout_ms = vpcb->vpcb_connect_timeout_ms;

	if (!vpcb->vpcb_in_conn) {
		vpcb->vpcb_in_conn = true;
		vpcb_ref(vpcb);
		LIST_INSERT_HEAD(&vsock_conn_list, vpcb, vpcb_conn_link);
	}
	if (!vpcb->vpcb_timer_armed) {
		vpcb->vpcb_timer_armed = true;
		vpcb_ref(vpcb);
		callout_reset(&vpcb->vpcb_connect_timer,
		    imax(1, (timeout_ms * hz) / 1000),
		    vsock_connect_timeout, vpcb);
	}
	soisconnecting(so);
	mtx_unlock(&vpcb->vpcb_mtx);
	mtx_unlock(&vsock_tbl_mtx);

	error = vsock_dispatch_pkt(is_loopback, req_pkt);
	if (error != 0) {
		mtx_lock(&vpcb->vpcb_mtx);
		vpcb->vpcb_state = VSOCK_STATE_CLOSED;
		mtx_unlock(&vpcb->vpcb_mtx);
		soisdisconnected(so);
	}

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

	if (control != NULL) {
		m_freem(control);
		control = NULL;
	}
	if (flags & PRUS_OOB) {
		if (m != NULL)
			m_freem(m);
		lwkt_replymsg(&msg->lmsg, EOPNOTSUPP);
		return;
	}
	if (vpcb == NULL) {
		if (m != NULL)
			m_freem(m);
		lwkt_replymsg(&msg->lmsg, EINVAL);
		return;
	}

	mtx_lock(&vpcb->vpcb_mtx);
	if (vpcb->vpcb_state != VSOCK_STATE_CONNECTED) {
		mtx_unlock(&vpcb->vpcb_mtx);
		if (m != NULL)
			m_freem(m);
		lwkt_replymsg(&msg->lmsg, ENOTCONN);
		return;
	}
	if ((vpcb->vpcb_local_shutdown & VIRTIO_VSOCK_SHUTDOWN_SEND) ||
	    (vpcb->vpcb_peer_shutdown & VIRTIO_VSOCK_SHUTDOWN_RCV) ||
	    (so->so_state & SS_CANTSENDMORE)) {
		mtx_unlock(&vpcb->vpcb_mtx);
		if (m != NULL)
			m_freem(m);
		lwkt_replymsg(&msg->lmsg, EPIPE);
		return;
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

	vsock_flush_tx_unlock(vpcb);
	lwkt_replymsg(&msg->lmsg, error);
}

static void
vsock_rcvd(netmsg_t msg)
{
	struct socket *so = msg->base.nm_so;
	struct vsock_pcb *vpcb = so->so_pcb;
	struct vsock_pkt *upd = NULL;
	bool is_loopback = false;
	uint32_t delta;

	if (vpcb == NULL) {
		lwkt_replymsg(&msg->lmsg, EINVAL);
		return;
	}

	mtx_lock(&vpcb->vpcb_mtx);
	lwkt_gettoken(&so->so_rcv.ssb_token);
	vpcb->vpcb_fwd_cnt = vpcb->vpcb_rx_total - (uint32_t)so->so_rcv.ssb_cc;
	delta = vpcb->vpcb_fwd_cnt - vpcb->vpcb_last_fwd_cnt;
	if (vpcb->vpcb_state == VSOCK_STATE_CONNECTED &&
	    !(vpcb->vpcb_peer_shutdown & VIRTIO_VSOCK_SHUTDOWN_SEND) &&
	    (delta >= vpcb->vpcb_buf_alloc / 4 ||
	     (so->so_rcv.ssb_cc == 0 && delta > 0))) {
		upd = vsock_make_ctrl_pkt(
		    vpcb->vpcb_local_cid, vpcb->vpcb_local_port,
		    vpcb->vpcb_peer_cid, vpcb->vpcb_peer_port,
		    VIRTIO_VSOCK_OP_CREDIT_UPDATE, 0,
		    vpcb->vpcb_buf_alloc, vpcb->vpcb_fwd_cnt, M_NOWAIT);
		if (upd != NULL) {
			vpcb->vpcb_last_fwd_cnt = vpcb->vpcb_fwd_cnt;
			is_loopback = vpcb->vpcb_is_loopback;
		}
	}
	lwkt_reltoken(&so->so_rcv.ssb_token);
	mtx_unlock(&vpcb->vpcb_mtx);

	if (upd != NULL)
		vsock_dispatch_pkt(is_loopback, upd);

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
	struct vsock_pkt *pkt = NULL;
	bool is_loopback = false;

	if (vpcb == NULL) {
		lwkt_replymsg(&msg->lmsg, EINVAL);
		return;
	}

	mtx_lock(&vpcb->vpcb_mtx);
	is_loopback = vpcb->vpcb_is_loopback;
	if (vpcb->vpcb_state == VSOCK_STATE_CONNECTED ||
	    vpcb->vpcb_state == VSOCK_STATE_CONNECTING) {
		vpcb->vpcb_local_shutdown |=
		    VIRTIO_VSOCK_SHUTDOWN_RCV | VIRTIO_VSOCK_SHUTDOWN_SEND;
		if (vpcb->vpcb_state == VSOCK_STATE_CONNECTED) {
			pkt = vsock_make_ctrl_pkt(
			    vpcb->vpcb_local_cid, vpcb->vpcb_local_port,
			    vpcb->vpcb_peer_cid, vpcb->vpcb_peer_port,
			    VIRTIO_VSOCK_OP_SHUTDOWN,
			    VIRTIO_VSOCK_SHUTDOWN_RCV | VIRTIO_VSOCK_SHUTDOWN_SEND,
			    vpcb->vpcb_buf_alloc, vpcb->vpcb_fwd_cnt,
			    M_NOWAIT);
		} else if (!vpcb->vpcb_rst_sent) {
			pkt = vsock_make_ctrl_pkt(
			    vpcb->vpcb_local_cid, vpcb->vpcb_local_port,
			    vpcb->vpcb_peer_cid, vpcb->vpcb_peer_port,
			    VIRTIO_VSOCK_OP_RST, 0, 0, 0, M_NOWAIT);
			if (pkt != NULL)
				vpcb->vpcb_rst_sent = true;
		}
		vpcb->vpcb_state = VSOCK_STATE_CLOSING;
	}
	mtx_unlock(&vpcb->vpcb_mtx);

	soisdisconnected(so);
	if (pkt != NULL)
		vsock_dispatch_pkt(is_loopback, pkt);

	lwkt_replymsg(&msg->lmsg, 0);
}

static void
vsock_detach_common(struct socket *so, int abort_err)
{
	struct vsock_pcb *vpcb = so->so_pcb;
	struct vsock_pkt *rst = NULL;
	bool is_loopback = false;
	bool stop_timer = false;

	if (vpcb == NULL)
		return;

	mtx_lock(&vsock_tbl_mtx);
	mtx_lock(&vpcb->vpcb_mtx);
	is_loopback = vpcb->vpcb_is_loopback;
	if ((vpcb->vpcb_state == VSOCK_STATE_CONNECTING ||
	     vpcb->vpcb_state == VSOCK_STATE_CONNECTED) &&
	    !vpcb->vpcb_rst_sent) {
		rst = vsock_make_ctrl_pkt(
		    vpcb->vpcb_local_cid, vpcb->vpcb_local_port,
		    vpcb->vpcb_peer_cid, vpcb->vpcb_peer_port,
		    VIRTIO_VSOCK_OP_RST, 0, 0, 0, M_NOWAIT);
		if (rst != NULL)
			vpcb->vpcb_rst_sent = true;
	}
	vpcb->vpcb_state = VSOCK_STATE_CLOSED;
	vpcb->vpcb_so = NULL;
	so->so_pcb = NULL;
	if (vpcb->vpcb_timer_armed) {
		vpcb->vpcb_timer_armed = false;
		stop_timer = true;
	}
	vsock_table_remove_locked(vpcb);
	mtx_unlock(&vpcb->vpcb_mtx);
	mtx_unlock(&vsock_tbl_mtx);

	if (stop_timer && callout_stop(&vpcb->vpcb_connect_timer))
		vpcb_drop(vpcb);
	callout_terminate(&vpcb->vpcb_connect_timer);

	if (abort_err != 0)
		so->so_error = abort_err;
	soisdisconnected(so);
	sofree(so);

	if (rst != NULL)
		vsock_dispatch_pkt(is_loopback, rst);

	vpcb_drop(vpcb);
}

static void
vsock_detach(netmsg_t msg)
{
	vsock_detach_common(msg->base.nm_so, 0);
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
	struct socket *so = msg->base.nm_so;
	struct vsock_pcb *vpcb = so->so_pcb;
	uint32_t cid, port;

	if (vpcb == NULL) {
		lwkt_replymsg(&msg->lmsg, EINVAL);
		return;
	}

	mtx_lock(&vpcb->vpcb_mtx);
	cid = vpcb->vpcb_local_cid;
	port = vpcb->vpcb_local_port;
	mtx_unlock(&vpcb->vpcb_mtx);

	*msg->sockaddr.nm_nam = vsock_dup_sockaddr(cid, port);
	lwkt_replymsg(&msg->lmsg, 0);
}

static void
vsock_peeraddr(netmsg_t msg)
{
	struct socket *so = msg->base.nm_so;
	struct vsock_pcb *vpcb = so->so_pcb;
	uint32_t cid, port;

	if (vpcb == NULL) {
		lwkt_replymsg(&msg->lmsg, EINVAL);
		return;
	}

	mtx_lock(&vpcb->vpcb_mtx);
	if (vpcb->vpcb_state != VSOCK_STATE_CONNECTED &&
	    vpcb->vpcb_state != VSOCK_STATE_CONNECTING) {
		mtx_unlock(&vpcb->vpcb_mtx);
		lwkt_replymsg(&msg->lmsg, ENOTCONN);
		return;
	}
	cid = vpcb->vpcb_peer_cid;
	port = vpcb->vpcb_peer_port;
	mtx_unlock(&vpcb->vpcb_mtx);

	*msg->peeraddr.nm_nam = vsock_dup_sockaddr(cid, port);
	lwkt_replymsg(&msg->lmsg, 0);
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

void
vsock_ctloutput(netmsg_t msg)
{
	struct socket *so = msg->base.nm_so;
	struct sockopt *sopt = msg->ctloutput.nm_sopt;
	struct vsock_pcb *vpcb = so->so_pcb;
	uint64_t val64;
	struct timeval tv;
	int error = 0;

	if (vpcb == NULL) {
		lwkt_replymsg(&msg->lmsg, EINVAL);
		return;
	}
	if (sopt->sopt_level != SOL_VSOCK) {
		lwkt_replymsg(&msg->lmsg, ENOPROTOOPT);
		return;
	}

	switch (sopt->sopt_dir) {
	case SOPT_SET:
		switch (sopt->sopt_name) {
		case SO_VM_SOCKETS_BUFFER_SIZE:
			error = soopt_to_kbuf(sopt, &val64, sizeof(val64),
			    sizeof(val64));
			if (error != 0)
				break;
			mtx_lock(&vpcb->vpcb_mtx);
			if (val64 < vpcb->vpcb_buf_min)
				val64 = vpcb->vpcb_buf_min;
			if (val64 > vpcb->vpcb_buf_max)
				val64 = vpcb->vpcb_buf_max;
			vpcb->vpcb_buf_alloc = (uint32_t)val64;
			mtx_unlock(&vpcb->vpcb_mtx);
			error = soreserve(so, (u_long)val64, (u_long)val64, NULL);
			break;
		case SO_VM_SOCKETS_BUFFER_MIN_SIZE:
			error = soopt_to_kbuf(sopt, &val64, sizeof(val64),
			    sizeof(val64));
			if (error != 0)
				break;
			if (val64 == 0 || val64 > VSOCK_MAX_BUF_SIZE) {
				error = EINVAL;
				break;
			}
			mtx_lock(&vpcb->vpcb_mtx);
			if (val64 > vpcb->vpcb_buf_max) {
				mtx_unlock(&vpcb->vpcb_mtx);
				error = EINVAL;
				break;
			}
			vpcb->vpcb_buf_min = (uint32_t)val64;
			mtx_unlock(&vpcb->vpcb_mtx);
			break;
		case SO_VM_SOCKETS_BUFFER_MAX_SIZE:
			error = soopt_to_kbuf(sopt, &val64, sizeof(val64),
			    sizeof(val64));
			if (error != 0)
				break;
			if (val64 > VSOCK_MAX_BUF_SIZE * 4) {
				error = EINVAL;
				break;
			}
			mtx_lock(&vpcb->vpcb_mtx);
			if (val64 < vpcb->vpcb_buf_min) {
				mtx_unlock(&vpcb->vpcb_mtx);
				error = EINVAL;
				break;
			}
			vpcb->vpcb_buf_max = (uint32_t)val64;
			mtx_unlock(&vpcb->vpcb_mtx);
			break;
		case SO_VM_SOCKETS_CONNECT_TIMEOUT:
			error = soopt_to_kbuf(sopt, &tv, sizeof(tv), sizeof(tv));
			if (error != 0)
				break;
			if (tv.tv_sec < 0 || tv.tv_usec < 0 ||
			    tv.tv_usec >= 1000000) {
				error = EINVAL;
				break;
			}
			mtx_lock(&vpcb->vpcb_mtx);
			vpcb->vpcb_connect_timeout_ms =
			    (uint32_t)(tv.tv_sec * 1000 + tv.tv_usec / 1000);
			if (vpcb->vpcb_connect_timeout_ms == 0)
				vpcb->vpcb_connect_timeout_ms = 1;
			mtx_unlock(&vpcb->vpcb_mtx);
			break;
		default:
			error = ENOPROTOOPT;
			break;
		}
		break;
	case SOPT_GET:
		mtx_lock(&vpcb->vpcb_mtx);
		switch (sopt->sopt_name) {
		case SO_VM_SOCKETS_BUFFER_SIZE:
			val64 = vpcb->vpcb_buf_alloc;
			mtx_unlock(&vpcb->vpcb_mtx);
			soopt_from_kbuf(sopt, &val64, sizeof(val64));
			break;
		case SO_VM_SOCKETS_BUFFER_MIN_SIZE:
			val64 = vpcb->vpcb_buf_min;
			mtx_unlock(&vpcb->vpcb_mtx);
			soopt_from_kbuf(sopt, &val64, sizeof(val64));
			break;
		case SO_VM_SOCKETS_BUFFER_MAX_SIZE:
			val64 = vpcb->vpcb_buf_max;
			mtx_unlock(&vpcb->vpcb_mtx);
			soopt_from_kbuf(sopt, &val64, sizeof(val64));
			break;
		case SO_VM_SOCKETS_CONNECT_TIMEOUT:
			tv.tv_sec = vpcb->vpcb_connect_timeout_ms / 1000;
			tv.tv_usec = (vpcb->vpcb_connect_timeout_ms % 1000) * 1000;
			mtx_unlock(&vpcb->vpcb_mtx);
			soopt_from_kbuf(sopt, &tv, sizeof(tv));
			break;
		default:
			mtx_unlock(&vpcb->vpcb_mtx);
			error = ENOPROTOOPT;
			break;
		}
		break;
	default:
		error = EOPNOTSUPP;
		break;
	}

	lwkt_replymsg(&msg->lmsg, error);
}

static void
vsock_rx_listen(struct vsock_pkt *pkt, bool is_loopback)
{
	struct vsock_pcb *head_vpcb, *child_vpcb;
	struct socket *head_so, *child_so;
	struct vsock_pkt *resp;
	uint32_t local_cid = (uint32_t)pkt->dst_cid;
	uint32_t peer_cid = (uint32_t)pkt->src_cid;
	uint32_t child_buf;

	head_vpcb = vsock_find_listening(local_cid, pkt->dst_port);
	if (head_vpcb == NULL) {
		vsock_send_rst_reply(pkt, is_loopback);
		return;
	}

	mtx_lock(&head_vpcb->vpcb_mtx);
	head_so = head_vpcb->vpcb_so;
	if (head_so == NULL || head_vpcb->vpcb_state != VSOCK_STATE_LISTENING) {
		mtx_unlock(&head_vpcb->vpcb_mtx);
		vpcb_drop(head_vpcb);
		vsock_send_rst_reply(pkt, is_loopback);
		return;
	}
	soreference(head_so);
	mtx_unlock(&head_vpcb->vpcb_mtx);
	vpcb_drop(head_vpcb);

	if (!(head_so->so_options & SO_ACCEPTCONN) ||
	    (head_so->so_state & SS_NOFDREF)) {
		sofree(head_so);
		vsock_send_rst_reply(pkt, is_loopback);
		return;
	}

	child_so = sonewconn_faddr(head_so, 0, NULL, TRUE);
	sofree(head_so);
	if (child_so == NULL) {
		vsock_send_rst_reply(pkt, is_loopback);
		return;
	}

	child_vpcb = child_so->so_pcb;
	mtx_lock(&vsock_tbl_mtx);
	mtx_lock(&child_vpcb->vpcb_mtx);
	/* Re-check duplicate 4-tuple under table lock. */
	{
		struct vsock_pcb *dup;

		LIST_FOREACH(dup, &vsock_conn_list, vpcb_conn_link) {
			if (dup->vpcb_local_cid == local_cid &&
			    dup->vpcb_local_port == pkt->dst_port &&
			    dup->vpcb_peer_cid == peer_cid &&
			    dup->vpcb_peer_port == pkt->src_port) {
				mtx_unlock(&child_vpcb->vpcb_mtx);
				mtx_unlock(&vsock_tbl_mtx);
				soabort_async(child_so, TRUE);
				sofree(child_so);
				vsock_send_rst_reply(pkt, is_loopback);
				return;
			}
		}
	}

	child_vpcb->vpcb_local_cid = local_cid;
	child_vpcb->vpcb_local_port = pkt->dst_port;
	child_vpcb->vpcb_peer_cid = peer_cid;
	child_vpcb->vpcb_peer_port = pkt->src_port;
	child_vpcb->vpcb_is_loopback = is_loopback;
	child_vpcb->vpcb_state = VSOCK_STATE_CONNECTED;
	child_vpcb->vpcb_peer_buf_alloc = pkt->buf_alloc;
	child_vpcb->vpcb_peer_fwd_cnt = pkt->fwd_cnt;
	child_vpcb->vpcb_in_conn = true;
	vpcb_ref(child_vpcb);
	LIST_INSERT_HEAD(&vsock_conn_list, child_vpcb, vpcb_conn_link);
	child_buf = child_vpcb->vpcb_buf_alloc;
	mtx_unlock(&child_vpcb->vpcb_mtx);
	mtx_unlock(&vsock_tbl_mtx);

	soisconnected(child_so);
	sofree(child_so);

	resp = vsock_make_ctrl_pkt(local_cid, pkt->dst_port,
	    peer_cid, pkt->src_port, VIRTIO_VSOCK_OP_RESPONSE, 0,
	    child_buf, 0, M_WAITOK);
	vsock_dispatch_pkt(is_loopback, resp);
}

void
vsock_core_rx(struct vsock_pkt *pkt)
{
	struct vsock_pcb *vpcb;
	struct socket *so;
	bool is_loopback;
	bool credit_grew;

	if (pkt == NULL || pkt->type != VIRTIO_VSOCK_TYPE_STREAM)
		return;

	is_loopback = (pkt->src_cid == VMADDR_CID_LOCAL &&
	    pkt->dst_cid == VMADDR_CID_LOCAL) ||
	    (pkt->src_cid == pkt->dst_cid &&
	     pkt->src_cid != VMADDR_CID_ANY);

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
	so = vpcb->vpcb_so;
	if (so == NULL) {
		mtx_unlock(&vpcb->vpcb_mtx);
		vpcb_drop(vpcb);
		vsock_send_rst_reply(pkt, is_loopback);
		return;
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
			bool stop_timer = vpcb->vpcb_timer_armed;

			vpcb->vpcb_timer_armed = false;
			vpcb->vpcb_state = VSOCK_STATE_CONNECTED;
			mtx_unlock(&vpcb->vpcb_mtx);
			if (stop_timer && callout_stop(&vpcb->vpcb_connect_timer))
				vpcb_drop(vpcb);
			soisconnected(so);
			sofree(so);
			vpcb_drop(vpcb);
			return;
		}
		mtx_unlock(&vpcb->vpcb_mtx);
		sofree(so);
		vpcb_drop(vpcb);
		return;

	case VIRTIO_VSOCK_OP_RW:
		if (vpcb->vpcb_state != VSOCK_STATE_CONNECTED ||
		    (vpcb->vpcb_peer_shutdown & VIRTIO_VSOCK_SHUTDOWN_SEND) ||
		    (vpcb->vpcb_local_shutdown & VIRTIO_VSOCK_SHUTDOWN_RCV) ||
		    (so->so_state & SS_CANTRCVMORE)) {
			mtx_unlock(&vpcb->vpcb_mtx);
			sofree(so);
			vpcb_drop(vpcb);
			vsock_send_rst_reply(pkt, is_loopback);
			return;
		}
		lwkt_gettoken(&so->so_rcv.ssb_token);
		if ((uint32_t)so->so_rcv.ssb_cc + pkt->len >
		    vpcb->vpcb_buf_max) {
			lwkt_reltoken(&so->so_rcv.ssb_token);
			mtx_unlock(&vpcb->vpcb_mtx);
			sofree(so);
			vpcb_drop(vpcb);
			vsock_send_rst_reply(pkt, is_loopback);
			return;
		}
		if (pkt->data != NULL && pkt->len > 0) {
			sbappendstream(&so->so_rcv.sb, pkt->data);
			pkt->data = NULL;
			vpcb->vpcb_rx_total += pkt->len;
			sorwakeup(so);
		}
		lwkt_reltoken(&so->so_rcv.ssb_token);
		if (credit_grew) {
			vsock_flush_tx_unlock(vpcb);
			sofree(so);
			vpcb_drop(vpcb);
			return;
		}
		mtx_unlock(&vpcb->vpcb_mtx);
		sofree(so);
		vpcb_drop(vpcb);
		return;

	case VIRTIO_VSOCK_OP_CREDIT_UPDATE:
		vsock_flush_tx_unlock(vpcb);
		sofree(so);
		vpcb_drop(vpcb);
		return;

	case VIRTIO_VSOCK_OP_CREDIT_REQUEST: {
		struct vsock_pkt *upd = NULL;

		if (vpcb->vpcb_state == VSOCK_STATE_CONNECTED) {
			upd = vsock_make_ctrl_pkt(
			    vpcb->vpcb_local_cid, vpcb->vpcb_local_port,
			    vpcb->vpcb_peer_cid, vpcb->vpcb_peer_port,
			    VIRTIO_VSOCK_OP_CREDIT_UPDATE, 0,
			    vpcb->vpcb_buf_alloc, vpcb->vpcb_fwd_cnt,
			    M_NOWAIT);
			if (upd != NULL)
				vpcb->vpcb_last_fwd_cnt = vpcb->vpcb_fwd_cnt;
		}
		mtx_unlock(&vpcb->vpcb_mtx);
		sofree(so);
		vpcb_drop(vpcb);
		if (upd != NULL)
			vsock_dispatch_pkt(is_loopback, upd);
		return;
	}

	case VIRTIO_VSOCK_OP_SHUTDOWN:
		vpcb->vpcb_peer_shutdown |= (int)(pkt->flags &
		    (VIRTIO_VSOCK_SHUTDOWN_RCV | VIRTIO_VSOCK_SHUTDOWN_SEND));
		mtx_unlock(&vpcb->vpcb_mtx);
		if (pkt->flags & VIRTIO_VSOCK_SHUTDOWN_SEND)
			socantrcvmore(so);
		if (pkt->flags & VIRTIO_VSOCK_SHUTDOWN_RCV)
			socantsendmore(so);
		sofree(so);
		vpcb_drop(vpcb);
		return;

	case VIRTIO_VSOCK_OP_RST: {
		bool was_connecting = (vpcb->vpcb_state == VSOCK_STATE_CONNECTING);
		bool peer_sent_eof =
		    (vpcb->vpcb_peer_shutdown & VIRTIO_VSOCK_SHUTDOWN_SEND) != 0;
		bool stop_timer = vpcb->vpcb_timer_armed;

		vpcb->vpcb_timer_armed = false;
		vpcb->vpcb_state = VSOCK_STATE_CLOSED;
		mtx_unlock(&vpcb->vpcb_mtx);

		if (stop_timer && callout_stop(&vpcb->vpcb_connect_timer))
			vpcb_drop(vpcb);

		mtx_lock(&vsock_tbl_mtx);
		if (vpcb->vpcb_in_conn) {
			LIST_REMOVE(vpcb, vpcb_conn_link);
			vpcb->vpcb_in_conn = false;
			vpcb_drop(vpcb);
		}
		mtx_unlock(&vsock_tbl_mtx);

		if (was_connecting)
			so->so_error = ECONNREFUSED;
		else if (!peer_sent_eof)
			so->so_error = ECONNRESET;
		soisdisconnected(so);
		sofree(so);
		vpcb_drop(vpcb);
		return;
	}

	default:
		mtx_unlock(&vpcb->vpcb_mtx);
		sofree(so);
		vpcb_drop(vpcb);
		return;
	}
}

void
vsock_core_transport_reset(void)
{
	struct vsock_pcb *p, *tmp;
	struct vsock_pcb_list reset_list = LIST_HEAD_INITIALIZER(reset_list);

	mtx_lock(&vsock_tbl_mtx);
	LIST_FOREACH_MUTABLE(p, &vsock_conn_list, vpcb_conn_link, tmp) {
		if (p->vpcb_is_loopback)
			continue;
		LIST_REMOVE(p, vpcb_conn_link);
		p->vpcb_in_conn = false;
		LIST_INSERT_HEAD(&reset_list, p, vpcb_conn_link);
	}
	mtx_unlock(&vsock_tbl_mtx);

	LIST_FOREACH_MUTABLE(p, &reset_list, vpcb_conn_link, tmp) {
		struct socket *so;
		bool stop_timer;

		LIST_REMOVE(p, vpcb_conn_link);
		mtx_lock(&p->vpcb_mtx);
		stop_timer = p->vpcb_timer_armed;
		p->vpcb_timer_armed = false;
		p->vpcb_state = VSOCK_STATE_CLOSED;
		so = p->vpcb_so;
		if (so != NULL)
			soreference(so);
		mtx_unlock(&p->vpcb_mtx);

		if (stop_timer && callout_stop(&p->vpcb_connect_timer))
			vpcb_drop(p);
		if (so != NULL) {
			so->so_error = ECONNRESET;
			soisdisconnected(so);
			sofree(so);
		}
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
