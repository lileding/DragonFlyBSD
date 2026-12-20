/*
 * Copyright (c) 2019 François Tigeot <ftigeot@wolfpond.org>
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

#include <linux/kthread.h>
#include <linux/sched.h>
#include <linux/slab.h>

#include <sys/kthread.h>

/*
 * Only kthread_run() callers need a persistent handle.  The RAS thread
 * exits on its own and may have finished before kthread_run() returns.
 */
struct task_struct {
	int (*fn)(void *);
	void *data;
	int result;
	struct completion exited;
};

static void
linux_ktfn_wrapper(void *arg)
{
	struct task_struct *task = arg;

	task->result = task->fn(task->data);
	complete(&task->exited);
}

struct task_struct *
kthread_run(int (*lfn)(void *), void *data, const char *namefmt, ...)
{
	struct task_struct *task;
	char name[MAXCOMLEN + 1];
	struct thread *td;
	__va_list args;

	task = kzalloc(sizeof(*task), GFP_KERNEL | M_NULLOK);
	if (task == NULL)
		return ERR_PTR(-ENOMEM);

	__va_start(args, namefmt);
	kvsnprintf(name, sizeof(name), namefmt, args);
	__va_end(args);
	if (kthread_alloc(linux_ktfn_wrapper, task, &td, "%s", name)) {
		kfree(task);
		return ERR_PTR(-ENOMEM);
	}
	task->fn = lfn;
	task->data = data;
	init_completion(&task->exited);
	lwkt_schedule(td);
	return task;
}

/* Join a self-terminating thread.  No caller polls a stop flag. */
int
kthread_stop(struct task_struct *task)
{
	int result;

	wait_for_completion(&task->exited);
	result = task->result;
	lockuninit(&task->exited.wait.lock);
	kfree(task);
	return result;
}

struct kthread_worker *
kthread_run_worker(unsigned int flags, const char *fmt, ...)
{
	struct kthread_worker *worker;
	char name[MAXCOMLEN + 1];
	va_list ap;

	if (flags)
		return ERR_PTR(-EINVAL);
	va_start(ap, fmt);
	kvsnprintf(name, sizeof(name), fmt, ap);
	va_end(ap);
	worker = kzalloc(sizeof(*worker), GFP_KERNEL | M_NULLOK);
	if (!worker)
		return ERR_PTR(-ENOMEM);
	worker->queue = create_singlethread_workqueue(name);
	if (!worker->queue) {
		kfree(worker);
		return ERR_PTR(-ENOMEM);
	}
	return worker;
}

static void
kthread_do_work(struct work_struct *work)
{
	struct kthread_work *kw = container_of(work, struct kthread_work, work);

	kw->func(kw);
}

void
kthread_init_work(struct kthread_work *kw, void (*func)(struct kthread_work *))
{
	kw->func = func;
	INIT_WORK(&kw->work, kthread_do_work);
}

bool
kthread_queue_work(struct kthread_worker *worker, struct kthread_work *kw)
{
	return queue_work(worker->queue, &kw->work);
}

bool
kthread_cancel_work_sync(struct kthread_work *kw)
{
	return cancel_work_sync(&kw->work);
}

void
kthread_flush_work(struct kthread_work *kw)
{
	flush_work(&kw->work);
}

void
kthread_flush_worker(struct kthread_worker *worker)
{
	flush_workqueue(worker->queue);
}

void
kthread_destroy_worker(struct kthread_worker *worker)
{
	destroy_workqueue(worker->queue);
	kfree(worker);
}
