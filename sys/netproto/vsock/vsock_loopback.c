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
#include <sys/kernel.h>
#include <sys/kthread.h>
#include <sys/mutex2.h>
#include <sys/queue.h>
#include <sys/systm.h>

#include <netproto/vsock/vsock_var.h>

static struct mtx vsock_lb_mtx;
static STAILQ_HEAD(, vsock_pkt) vsock_lb_queue =
    STAILQ_HEAD_INITIALIZER(vsock_lb_queue);
static struct thread *vsock_lb_td;

static void
vsock_loopback_thread(void *arg __unused)
{
	struct vsock_pkt *pkt;

	mtx_lock(&vsock_lb_mtx);
	for (;;) {
		pkt = STAILQ_FIRST(&vsock_lb_queue);
		if (pkt == NULL) {
			mtxsleep(&vsock_lb_queue, &vsock_lb_mtx, 0, "vsocklb", 0);
			continue;
		}
		STAILQ_REMOVE_HEAD(&vsock_lb_queue, link);
		mtx_unlock(&vsock_lb_mtx);

		vsock_core_rx(pkt);
		vsock_pkt_free(pkt);

		mtx_lock(&vsock_lb_mtx);
	}
}

void
vsock_loopback_init(void)
{
	int error;

	mtx_init(&vsock_lb_mtx, "vsocklb");
	error = kthread_create(vsock_loopback_thread, NULL, &vsock_lb_td,
	    "vsock_lb");
	if (error != 0)
		kprintf("vsock: failed to start loopback thread: %d\n", error);
}

int
vsock_loopback_send(struct vsock_pkt *pkt)
{
	if (pkt == NULL)
		return (EINVAL);

	mtx_lock(&vsock_lb_mtx);
	STAILQ_INSERT_TAIL(&vsock_lb_queue, pkt, link);
	wakeup(&vsock_lb_queue);
	mtx_unlock(&vsock_lb_mtx);
	return (0);
}
