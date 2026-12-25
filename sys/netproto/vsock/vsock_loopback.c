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
#include <sys/taskqueue.h>
#include <sys/mutex2.h>
#include <sys/queue.h>
#include <sys/systm.h>

#include <netproto/vsock/vsock_var.h>

static struct mtx vsock_lb_mtx;
static STAILQ_HEAD(, vsock_pkt) vsock_lb_queue =
    STAILQ_HEAD_INITIALIZER(vsock_lb_queue);
static struct task vsock_lb_task;

/* Keep delivery asynchronous so a reply never re-enters the sender. */
static void
vsock_loopback_task(void *arg __unused, int pending __unused)
{
	struct vsock_pkt *pkt;
	int n;

	for (n = 0; n < 64; n++) {
		mtx_lock(&vsock_lb_mtx);
		pkt = STAILQ_FIRST(&vsock_lb_queue);
		if (pkt != NULL)
			STAILQ_REMOVE_HEAD(&vsock_lb_queue, link);
		mtx_unlock(&vsock_lb_mtx);
		if (pkt == NULL)
			return;
		vsock_core_rx(pkt, true);
		vsock_pkt_free(pkt);
	}
	taskqueue_enqueue(taskqueue_thread[0], &vsock_lb_task);
}

void
vsock_loopback_init(void)
{
	mtx_init(&vsock_lb_mtx, "vsocklb");
	TASK_INIT(&vsock_lb_task, 0, vsock_loopback_task, NULL);
}

int
vsock_loopback_send(struct vsock_pkt *pkt)
{
	if (pkt == NULL)
		return (EINVAL);

	mtx_lock(&vsock_lb_mtx);
	STAILQ_INSERT_TAIL(&vsock_lb_queue, pkt, link);
	mtx_unlock(&vsock_lb_mtx);
	taskqueue_enqueue(taskqueue_thread[0], &vsock_lb_task);
	return (0);
}
