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
#include <sys/conf.h>
#include <sys/device.h>
#include <sys/domain.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/mbuf.h>
#include <sys/module.h>
#include <sys/mutex2.h>
#include <sys/protosw.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include <netproto/vsock/vsock_var.h>

static MALLOC_DEFINE(M_VSOCK_PKT, "vsockpkt", "AF_VSOCK control/data packets");

struct mtx vsock_tbl_mtx;
struct vsock_pcb_list vsock_bound_list = LIST_HEAD_INITIALIZER(vsock_bound_list);
struct vsock_pcb_list vsock_conn_list = LIST_HEAD_INITIALIZER(vsock_conn_list);

static const struct vsock_transport *vsock_active_tr;
static u_int vsock_tr_inflight;
static cdev_t vsock_dev;
static bool vsock_initialized;

static d_ioctl_t vsock_dev_ioctl;

static struct dev_ops vsock_cdevsw = {
	{ "vsock", 0, D_MPSAFE },
	.d_open = nullopen,
	.d_close = nullclose,
	.d_ioctl = vsock_dev_ioctl,
};

extern struct domain vsockdomain;

static struct protosw vsocksw[] = {
	{
		.pr_type = SOCK_STREAM,
		.pr_domain = &vsockdomain,
		.pr_protocol = 0,
		.pr_flags = PR_CONNREQUIRED | PR_WANTRCVD | PR_MPSAFE |
			    PR_SYNC_PORT,
		.pr_ctloutput = vsock_ctloutput,
		.pr_usrreqs = &vsock_usrreqs,
	},
};

struct domain vsockdomain = {
	.dom_family = AF_VSOCK,
	.dom_name = "vsock",
	.dom_init = vsock_domain_init,
	.dom_protosw = vsocksw,
	.dom_protoswNPROTOSW = &vsocksw[NELEM(vsocksw)],
	.dom_next = SLIST_ENTRY_INITIALIZER,
};

DOMAIN_SET(vsock);

SYSCTL_NODE(_net, PF_VSOCK, vsock, CTLFLAG_RW, 0, "VM Sockets");

static int
vsock_sysctl_local_cid(SYSCTL_HANDLER_ARGS)
{
	uint32_t cid = vsock_get_local_cid();
	return (SYSCTL_OUT(req, &cid, sizeof(cid)));
}

SYSCTL_PROC(_net_vsock, OID_AUTO, local_cid,
    CTLTYPE_UINT | CTLFLAG_RD, NULL, 0,
    vsock_sysctl_local_cid, "IU", "Local AF_VSOCK Context ID");

static int
vsock_dev_ioctl(struct dev_ioctl_args *ap)
{
	switch (ap->a_cmd) {
	case IOCTL_VM_SOCKETS_GET_LOCAL_CID:
		*(uint32_t *)ap->a_data = vsock_get_local_cid();
		return (0);
	default:
		return (ENOTTY);
	}
}

void
vsock_domain_init(void)
{
	if (vsock_initialized)
		return;
	vsock_initialized = true;

	mtx_init(&vsock_tbl_mtx, "vsocktbl");
	vsock_loopback_init();
	vsock_dev = make_dev(&vsock_cdevsw, 0, UID_ROOT, GID_WHEEL, 0666,
	    "vsock");
}

struct vsock_pkt *
vsock_pkt_alloc(int mflags)
{
	return (kmalloc(sizeof(struct vsock_pkt), M_VSOCK_PKT,
	    mflags | M_ZERO));
}

void
vsock_pkt_free(struct vsock_pkt *pkt)
{
	if (pkt == NULL)
		return;
	if (pkt->data != NULL) {
		m_freem(pkt->data);
		pkt->data = NULL;
	}
	kfree(pkt, M_VSOCK_PKT);
}

uint32_t
vsock_get_local_cid(void)
{
	const struct vsock_transport *tr;
	uint32_t cid = VMADDR_CID_ANY;

	mtx_lock(&vsock_tbl_mtx);
	tr = vsock_active_tr;
	if (tr != NULL && tr->get_local_cid != NULL) {
		vsock_tr_inflight++;
		mtx_unlock(&vsock_tbl_mtx);
		cid = tr->get_local_cid(tr->priv);
		mtx_lock(&vsock_tbl_mtx);
		vsock_tr_inflight--;
		if (vsock_tr_inflight == 0)
			wakeup(&vsock_tr_inflight);
	}
	mtx_unlock(&vsock_tbl_mtx);
	return (cid);
}

int
vsock_transport_send(struct vsock_pkt *pkt)
{
	const struct vsock_transport *tr;
	int error;

	mtx_lock(&vsock_tbl_mtx);
	tr = vsock_active_tr;
	if (tr == NULL || tr->send_pkt == NULL) {
		mtx_unlock(&vsock_tbl_mtx);
		vsock_pkt_free(pkt);
		return (ENODEV);
	}
	vsock_tr_inflight++;
	mtx_unlock(&vsock_tbl_mtx);

	error = tr->send_pkt(tr->priv, pkt);

	mtx_lock(&vsock_tbl_mtx);
	vsock_tr_inflight--;
	if (vsock_tr_inflight == 0)
		wakeup(&vsock_tr_inflight);
	mtx_unlock(&vsock_tbl_mtx);

	return (error);
}

int
vsock_transport_register(const struct vsock_transport *tr)
{
	if (tr == NULL || tr->get_local_cid == NULL || tr->send_pkt == NULL)
		return (EINVAL);

	mtx_lock(&vsock_tbl_mtx);
	if (vsock_active_tr != NULL) {
		mtx_unlock(&vsock_tbl_mtx);
		return (EBUSY);
	}
	vsock_active_tr = tr;
	mtx_unlock(&vsock_tbl_mtx);
	return (0);
}

int
vsock_transport_unregister(const struct vsock_transport *tr)
{
	mtx_lock(&vsock_tbl_mtx);
	if (vsock_active_tr != tr) {
		mtx_unlock(&vsock_tbl_mtx);
		return (ENOENT);
	}
	if (vsock_has_active_remote()) {
		mtx_unlock(&vsock_tbl_mtx);
		return (EBUSY);
	}
	vsock_active_tr = NULL;
	while (vsock_tr_inflight > 0)
		mtxsleep(&vsock_tr_inflight, &vsock_tbl_mtx, 0, "vstrun", hz);
	mtx_unlock(&vsock_tbl_mtx);
	return (0);
}

static int
vsock_modevent(module_t mod __unused, int type, void *data __unused)
{
	switch (type) {
	case MOD_LOAD:
		return (0);
	case MOD_UNLOAD:
		/* net_add_domain() has no matching unregister path in kernel. */
		return (EBUSY);
	default:
		return (EOPNOTSUPP);
	}
}

static moduledata_t vsock_mod = {
	"vsock",
	vsock_modevent,
	NULL
};

DECLARE_MODULE(vsock, vsock_mod, SI_SUB_PROTO_DOMAIN, SI_ORDER_ANY);
MODULE_VERSION(vsock, 1);
