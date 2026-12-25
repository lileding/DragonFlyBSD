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

#ifndef _NETPROTO_VSOCK_VAR_H_
#define _NETPROTO_VSOCK_VAR_H_

#include <sys/param.h>
#include <sys/callout.h>
#include <sys/mutex.h>
#include <sys/protosw.h>
#include <sys/queue.h>
#include <sys/taskqueue.h>
#include <sys/time.h>
#include <sys/vsock.h>

#define	VSOCK_DEFAULT_BUF_SIZE		(64 * 1024)
#define	VSOCK_MIN_BUF_SIZE		4096
#define	VSOCK_MAX_BUF_SIZE		(256 * 1024)
#define	VSOCK_MAX_PKT_PAYLOAD		4096

#define	VSOCK_MIN_EPH_PORT		1024U
#define	VSOCK_MAX_EPH_PORT		65535U

enum vsock_conn_state {
	VSOCK_STATE_CLOSED = 0,
	VSOCK_STATE_BOUND,
	VSOCK_STATE_LISTENING,
	VSOCK_STATE_CONNECTING,
	VSOCK_STATE_CONNECTED,
};

struct vsock_pcb {
	struct mtx		vpcb_mtx;
	volatile u_int		vpcb_refcnt;
	struct socket		*vpcb_so;

	uint32_t		vpcb_local_cid;
	uint32_t		vpcb_bound_cid;
	uint32_t		vpcb_local_port;
	uint32_t		vpcb_peer_cid;
	uint32_t		vpcb_peer_port;

	enum vsock_conn_state	vpcb_state;
	int			vpcb_peer_shutdown;
	int			vpcb_local_shutdown;
	bool			vpcb_is_loopback;
	bool			vpcb_in_bound;
	bool			vpcb_in_conn;
	bool			vpcb_accepted;
	bool			vpcb_credit_req_sent;
	bool			vpcb_shutdown_pending;
	bool			vpcb_tx_busy;
	bool			vpcb_credit_pending;
	bool			vpcb_detach_pending;

	uint32_t		vpcb_buf_alloc;
	uint32_t		vpcb_rx_limit;	/* includes credit already granted */
	uint32_t		vpcb_buf_min;
	uint32_t		vpcb_buf_max;
	uint32_t		vpcb_rx_total;
	uint32_t		vpcb_fwd_cnt;
	uint32_t		vpcb_last_fwd_cnt;
	uint32_t		vpcb_tx_cnt;
	uint32_t		vpcb_peer_buf_alloc;
	uint32_t		vpcb_peer_fwd_cnt;

	struct callout		vpcb_timer;
	struct task		vpcb_close_task;
	struct timeval		vpcb_connect_timeout;

	LIST_ENTRY(vsock_pcb)	vpcb_bound_link;
	LIST_ENTRY(vsock_pcb)	vpcb_conn_link;
	TAILQ_ENTRY(vsock_pcb)	vpcb_retry_link;
};

LIST_HEAD(vsock_pcb_list, vsock_pcb);

extern struct mtx		vsock_tbl_mtx;
extern struct vsock_pcb_list	vsock_bound_list;
extern struct vsock_pcb_list	vsock_conn_list;
extern struct pr_usrreqs	vsock_usrreqs;

void	 vsock_ctloutput(netmsg_t msg);
void	 vsock_domain_init(void);
void	 vsock_retry_init(void);
void	 vsock_loopback_init(void);
int	 vsock_loopback_send(struct vsock_pkt *pkt);
uint32_t vsock_get_local_cid(void);
uint32_t vsock_local_cid_locked(void);
int	 vsock_transport_send(struct vsock_pkt *pkt);
bool	 vsock_has_active_remote(void);

#endif /* !_NETPROTO_VSOCK_VAR_H_ */
