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
   All Linux threads/processes have an associated task_struct
   a kthread is a pure kernel thread without userland context
*/

/* The caller owns the handle until kthread_stop(), even on early exit. */
struct linux_kthread {
	struct task_struct task;
	/* Protected by task.kt_spin, including the exit/park handoff. */
	unsigned int parkers;
	bool exited;
};

static void
linux_ktfn_wrapper(void *arg)
{
	struct linux_kthread *kt = arg;
	struct task_struct *task = &kt->task;

	task->kt_exitvalue = task->kt_fn(task->kt_fndata);
	curthread->td_linux_task = NULL;
	spin_lock(&task->kt_spin);
	task->dfly_td = NULL;
	kt->exited = true;
	wakeup(kt);
	spin_unlock(&task->kt_spin);
	/* Returning lets lwkt_exit() reap the underlying thread. */
}

struct task_struct *
kthread_run(int (*lfn)(void *), void *data, const char *namefmt, ...)
{
	struct linux_kthread *kt;
	struct task_struct *task;
	char name[MAXCOMLEN + 1];
	struct thread *td;
	__va_list args;
	int ret;

	kt = kzalloc(sizeof(*kt), GFP_KERNEL | M_NULLOK);
	if (!kt)
		return ERR_PTR(-ENOMEM);
	task = &kt->task;

	__va_start(args, namefmt);
	kvsnprintf(name, sizeof(name), namefmt, args);
	__va_end(args);
	ret = kthread_alloc(linux_ktfn_wrapper, kt, &td, "%s", name);
	if (ret) {
		kfree(kt);
		return ERR_PTR(-ENOMEM);
	}

	task->dfly_td = td;
	td->td_linux_task = task;

	task->mm = NULL;	/* kthreads have no userland address space */

	task->kt_fn = lfn;
	task->kt_fndata = data;
	spin_init(&task->kt_spin, "tspin1");

	/* Start the thread here */
	lwkt_schedule(td);

	return task;
}

#define KTHREAD_SHOULD_STOP 1
#define KTHREAD_SHOULD_PARK 2
#define KTHREAD_IS_PARKED 4

bool
kthread_should_stop(void)
{
	return test_bit(KTHREAD_SHOULD_STOP, &current->kt_flags);
}

int
kthread_stop(struct task_struct *ts)
{
	struct linux_kthread *kt = container_of(ts, struct linux_kthread, task);
	int ret;

	spin_lock(&ts->kt_spin);
	set_bit(KTHREAD_SHOULD_STOP, &ts->kt_flags);
	clear_bit(KTHREAD_SHOULD_PARK, &ts->kt_flags);
	wakeup(kt);
	spin_unlock(&ts->kt_spin);
	wake_up_process(ts);

	spin_lock(&ts->kt_spin);
	while (!kt->exited || kt->parkers)
		ssleep(kt, &ts->kt_spin, 0, "ktstop", 0);
	ret = ts->kt_exitvalue;
	spin_unlock(&ts->kt_spin);
	kfree(kt);
	return ret;
}

int
kthread_park(struct task_struct *ts)
{
	struct linux_kthread *kt = container_of(ts, struct linux_kthread, task);
	int ret;

	spin_lock(&ts->kt_spin);
	if (kt->exited || test_bit(KTHREAD_SHOULD_STOP, &ts->kt_flags)) {
		spin_unlock(&ts->kt_spin);
		return -ENOSYS;
	}
	/* Reassert the request even if the last unpark has not run yet. */
	set_bit(KTHREAD_SHOULD_PARK, &ts->kt_flags);
	if (ts == curthread->td_linux_task ||
	    test_bit(KTHREAD_IS_PARKED, &ts->kt_flags)) {
		spin_unlock(&ts->kt_spin);
		return 0;
	}
	++kt->parkers;
	spin_unlock(&ts->kt_spin);
	wake_up_process(ts);
	spin_lock(&ts->kt_spin);
	while (!kt->exited && test_bit(KTHREAD_SHOULD_PARK, &ts->kt_flags) &&
	    !test_bit(KTHREAD_IS_PARKED, &ts->kt_flags))
		ssleep(kt, &ts->kt_spin, 0, "ktpark", 0);
	ret = kt->exited || test_bit(KTHREAD_SHOULD_STOP, &ts->kt_flags) ?
	    -ENOSYS : 0;
	if (--kt->parkers == 0)
		wakeup(kt);
	spin_unlock(&ts->kt_spin);
	return ret;
}

void
kthread_unpark(struct task_struct *ts)
{
	struct linux_kthread *kt = container_of(ts, struct linux_kthread, task);

	spin_lock(&ts->kt_spin);
	clear_bit(KTHREAD_SHOULD_PARK, &ts->kt_flags);
	wakeup(kt);
	spin_unlock(&ts->kt_spin);
}

bool
kthread_should_park(void)
{
	return test_bit(KTHREAD_SHOULD_PARK, &current->kt_flags);
}

void
kthread_parkme(void)
{
	struct task_struct *ts = current;
	struct linux_kthread *kt = container_of(ts, struct linux_kthread, task);

	spin_lock(&ts->kt_spin);
	while (kthread_should_park() && !kthread_should_stop()) {
		ts->state = TASK_UNINTERRUPTIBLE;
		set_bit(KTHREAD_IS_PARKED, &ts->kt_flags);
		wakeup(kt);
		ssleep(kt, &ts->kt_spin, 0, "parkme", 0);
	}
	clear_bit(KTHREAD_IS_PARKED, &ts->kt_flags);
	ts->state = TASK_RUNNING;
	spin_unlock(&ts->kt_spin);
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
