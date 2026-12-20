/*
 * Copyright (c) 2017-2019 François Tigeot <ftigeot@wolfpond.org>
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice unmodified, this list of conditions, and the following
 *    disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#ifndef _LINUX_KTHREAD_H_
#define _LINUX_KTHREAD_H_

#include <linux/err.h>
#include <linux/sched.h>

struct task_struct *
kthread_run(int (*fn)(void *lfnarg), void *data, const char *namefmt, ...);

int kthread_stop(struct task_struct *k);

bool kthread_should_stop(void);

int kthread_park(struct task_struct *k);
void kthread_unpark(struct task_struct *k);
bool kthread_should_park(void);
void kthread_parkme(void);

#include <linux/workqueue.h>

/* Each vblank worker has a dedicated single-consumer DragonFly queue. */
struct kthread_worker {
	struct workqueue_struct *queue;
};

struct kthread_work {
	struct work_struct work;
	void (*func)(struct kthread_work *);
};

struct kthread_worker *kthread_run_worker(unsigned int, const char *, ...)
    __printflike(2, 3);
void kthread_destroy_worker(struct kthread_worker *);
void kthread_init_work(struct kthread_work *, void (*)(struct kthread_work *));
bool kthread_queue_work(struct kthread_worker *, struct kthread_work *);
bool kthread_cancel_work_sync(struct kthread_work *);
void kthread_flush_work(struct kthread_work *);
void kthread_flush_worker(struct kthread_worker *);

#endif	/* _LINUX_KTHREAD_H_ */
