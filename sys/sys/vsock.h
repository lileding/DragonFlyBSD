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

#ifndef _SYS_VSOCK_H_
#define _SYS_VSOCK_H_

#include <sys/cdefs.h>
#include <sys/ioccom.h>
#include <sys/socket.h>
#include <machine/stdint.h>

#ifndef _SA_FAMILY_T_DECLARED
typedef	__uint8_t	sa_family_t;
#define	_SA_FAMILY_T_DECLARED
#endif

#define	VMADDR_CID_ANY		0xffffffffU
#define	VMADDR_CID_HYPERVISOR	0U
#define	VMADDR_CID_LOCAL	1U
#define	VMADDR_CID_HOST		2U
#define	VMADDR_PORT_ANY		0xffffffffU

struct sockaddr_vm {
	__uint8_t	svm_len;	/* sizeof(struct sockaddr_vm) */
	sa_family_t	svm_family;	/* AF_VSOCK */
	__uint16_t	svm_reserved1;	/* must be 0 */
	__uint32_t	svm_port;	/* port in host byte order */
	__uint32_t	svm_cid;	/* CID in host byte order */
	__uint8_t	svm_zero[4];	/* zero padding */
};

#define	SOL_VSOCK			AF_VSOCK

#define	SO_VM_SOCKETS_BUFFER_SIZE	0
#define	SO_VM_SOCKETS_BUFFER_MIN_SIZE	1
#define	SO_VM_SOCKETS_BUFFER_MAX_SIZE	2
#define	SO_VM_SOCKETS_CONNECT_TIMEOUT	6

#define	IOCTL_VM_SOCKETS_GET_LOCAL_CID	_IOR('V', 0, __uint32_t)

#ifdef _KERNEL

#include <sys/queue.h>

#define	VIRTIO_VSOCK_TYPE_STREAM	1

#define	VIRTIO_VSOCK_OP_INVALID		0
#define	VIRTIO_VSOCK_OP_REQUEST		1
#define	VIRTIO_VSOCK_OP_RESPONSE	2
#define	VIRTIO_VSOCK_OP_RST		3
#define	VIRTIO_VSOCK_OP_SHUTDOWN	4
#define	VIRTIO_VSOCK_OP_RW		5
#define	VIRTIO_VSOCK_OP_CREDIT_UPDATE	6
#define	VIRTIO_VSOCK_OP_CREDIT_REQUEST	7

#define	VIRTIO_VSOCK_SHUTDOWN_RCV	(1U << 0)
#define	VIRTIO_VSOCK_SHUTDOWN_SEND	(1U << 1)

struct mbuf;

struct vsock_pkt {
	uint64_t	src_cid;
	uint64_t	dst_cid;
	uint32_t	src_port;
	uint32_t	dst_port;
	uint32_t	len;
	uint16_t	type;
	uint16_t	op;
	uint32_t	flags;
	uint32_t	buf_alloc;
	uint32_t	fwd_cnt;
	struct mbuf	*data;
	STAILQ_ENTRY(vsock_pkt)	link;
};

struct vsock_transport {
	volatile unsigned int refs;
	/* get_local_cid runs under the table lock. send_pkt consumes pkt. */
	uint32_t	(*get_local_cid)(void *priv);
	int		(*send_pkt)(void *priv, struct vsock_pkt *pkt);
	void		*priv;
};

int		 vsock_transport_register(struct vsock_transport *tr);
int		 vsock_transport_unregister(struct vsock_transport *tr);
void		 vsock_core_rx(struct vsock_pkt *pkt, bool loopback);
void		 vsock_core_tx_error(const struct vsock_pkt *, int);
void		 vsock_core_transport_reset(void);
void		 vsock_core_tx_space(void);
struct vsock_pkt *vsock_pkt_alloc(int mflags);
void		 vsock_pkt_free(struct vsock_pkt *pkt);

#endif /* _KERNEL */

#endif /* !_SYS_VSOCK_H_ */
