/*
 * Copyright (c) 2015-2020 François Tigeot <ftigeot@wolfpond.org>
 * Copyright (c) 2020 Matthew Dillon <dillon@backplane.com>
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

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/thread2.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <asm/current.h>

#include <sys/kthread.h>

/*
   Running behaviour, from kernel.org docs:
   - While there are work items on the workqueue the worker executes the functions
   associated with the work items one after the other.
   - When there is no work item left on the workqueue the worker becomes idle.

   There are two worker-pools,
   one for normal work items
   and the other for high priority ones, for each possible CPU
   and some extra worker-pools to serve work items queued on unbound workqueues
   - the number of these backing pools is dynamic.
 */

/* XXX: Linux functions often enable/disable irqs on the CPU they run on
 * this should be investigated */

struct workqueue_struct *system_wq;
struct workqueue_struct *system_highpri_wq;
struct workqueue_struct *system_long_wq;
struct workqueue_struct *system_unbound_wq;
struct workqueue_struct *system_power_efficient_wq;

/*
 * An idle work item may outlive its last queue.  The callback may also
 * free the item, so the worker cannot clear its hint after the callback.
 * Validate a hint by address before dereferencing it.  Removal takes
 * the registry lock exclusively, then waits for the worker lock.
 */
static struct lock live_lock = LOCK_INITIALIZER("wqlive", 0, 0);
static SLIST_HEAD(, workqueue_worker) live_workers[128];
#define WORKER_BUCKET(w) (&live_workers[((uintptr_t)(w) >> 6) % nitems(live_workers)])

static struct workqueue_worker *
lock_owner(struct work_struct *work)
{
	struct workqueue_worker *hint, *worker;

	while ((hint = READ_ONCE(work->worker)) != NULL) {
		lockmgr(&live_lock, LK_SHARED);
		SLIST_FOREACH(worker, WORKER_BUCKET(hint), live_entry) {
			if (worker == hint)
				break;
		}
		if (worker)
			lockmgr(&worker->worker_lock, LK_EXCLUSIVE);
		else
			atomic_cmpset_ptr(&work->worker, hint, NULL);
		lockmgr(&live_lock, LK_RELEASE);
		if (worker) {
			if (work->worker == worker)
				return worker;
			lockmgr(&worker->worker_lock, LK_RELEASE);
		}
	}
	return NULL;
}

/* Never reacquire a retired worker lock on return from sleep. */
static void
wait_on_worker(struct workqueue_worker *worker, const char *msg)
{
	void *chan = &worker->ws_current;

	tsleep_interlock(chan, 0);
	lockmgr(&worker->worker_lock, LK_RELEASE);
	tsleep(chan, PINTERLOCKED, msg, 1);
}

static inline void
process_all_work(struct workqueue_worker *worker)
{
	struct work_struct *work;

	while (STAILQ_FIRST(&worker->ws_list_head)) {
		work = STAILQ_FIRST(&worker->ws_list_head);
		STAILQ_REMOVE_HEAD(&worker->ws_list_head, ws_entries);
		work->on_queue = false;

		/* work->func() may free the item: only the worker is used */
		worker->ws_current = work;
		lockmgr(&worker->worker_lock, LK_RELEASE);
		work->func(work);
		lwkt_yield();
		lockmgr(&worker->worker_lock, LK_EXCLUSIVE);
		worker->ws_current = NULL;
		wakeup(&worker->ws_current);
	}
	wakeup(&worker->ws_current);
}

static void
wq_worker_thread(void *arg)
{
	struct workqueue_worker *worker = arg;

	lockmgr(&worker->worker_lock, LK_EXCLUSIVE);
	while (1) {
		process_all_work(worker);
		if (worker->stopping)
			break;
		lksleep(worker, &worker->worker_lock, 0, "wqidle", 0);
	}
	if (curthread->td_linux_task)
		linux_task_drop(curthread);
	worker->worker_thread = NULL;
	wakeup(worker);
	lockmgr(&worker->worker_lock, LK_RELEASE);
}

static struct workqueue_worker *_workqueue_worker(struct workqueue_struct *wq);

/* A running item stays on its worker, including when it requeues itself. */
static bool
_queue_work_worker(struct workqueue_struct *wq, struct workqueue_worker *target,
    struct work_struct *work, bool force)
{
	struct workqueue_worker *worker;
	bool queued = false;

	for (;;) {
		worker = lock_owner(work);
		if (!worker) {
			lockmgr(&target->worker_lock, LK_EXCLUSIVE);
			if (!atomic_cmpset_ptr(&work->worker, NULL, target)) {
				lockmgr(&target->worker_lock, LK_RELEASE);
				continue;
			}
			worker = target;
		}
		if (work->on_queue || (!force && (work->canceling ||
		    wq->nr_drainers || worker->wq->nr_drainers)))
			break;
		if (worker->wq != wq && worker->ws_current != work) {
			work->worker = NULL;
			lockmgr(&worker->worker_lock, LK_RELEASE);
			continue;
		}
		STAILQ_INSERT_TAIL(&worker->ws_list_head, work, ws_entries);
		work->on_queue = true;
		wakeup_one(worker);
		queued = true;
		break;
	}
	lockmgr(&worker->worker_lock, LK_RELEASE);
	return queued;
}

static struct workqueue_worker *
_workqueue_worker(struct workqueue_struct *wq)
{
	struct workqueue_worker *worker;

	if (wq->num_workers <= 1)
		return (&(*wq->workers)[0]);

	worker = &(*wq->workers)[mycpuid];

	/*
	 * Do not append to the list of the worker that is calling us: it does
	 * not look at that list again until its current item returns, so an
	 * item that queues more work and then waits for it would only be
	 * released by its own timeout.
	 */
	if (worker->worker_thread == curthread)
		worker = &(*wq->workers)[(mycpuid + 1) % wq->num_workers];

	return (worker);
}

bool
queue_work(struct workqueue_struct *wq, struct work_struct *work)
{
	return _queue_work_worker(wq, _workqueue_worker(wq), work, false);
}

/*
 * The logical state of a delayed work lives under dw_lock; the callout is
 * only a wake-up and is lock-aided on dw_lock, so softclock holds it around
 * the callback and every callout_* call is made with it held.  Lock order:
 * dw_lock before a worker lock (the callback queues the work under
 * dw_lock), never the other way round.
 */
static void
_delayed_work_fn(void *arg)
{
	struct delayed_work *dw = arg;

	/* dw_lock is held by softclock around this call (callout_init_lk) */
	if (!dw->pending) {
		/* A stale invocation: a cancel or a flush took the arm */
	} else if ((int)((u_int)ticks - (u_int)dw->expires) >= 0) {
		dw->pending = false;
		/*
		 * Only a cancel may make the arm disappear: a drain refusal
		 * must not turn a later cancel into a false positive.
		 */
		if (!queue_work(dw->wq, &dw->work) && dw->work.canceling != 0)
			dw->suppressed = true;
	} else {
		/* Fired before the logical deadline (deferred reset): re-arm */
		callout_reset(&dw->timer,
		    (int)((u_int)dw->expires - (u_int)ticks), _delayed_work_fn,
		    dw);
	}
}

/* Return true if the work was queued by this call */
bool
queue_delayed_work(struct workqueue_struct *wq, struct delayed_work *work,
    unsigned long delay)
{
	bool queued = false;

	if (delay > INT_MAX)
		delay = INT_MAX;
	lockmgr(&work->dw_lock, LK_EXCLUSIVE);
	if (!work->pending && !work->work.on_queue &&
	    work->work.canceling == 0) {
		if (delay == 0) {
			queued = queue_work(wq, &work->work);
		} else {
			work->wq = wq;
			work->expires = (int)((u_int)ticks + (u_int)delay);
			work->pending = true;
			work->suppressed = false;
			callout_reset(&work->timer, (int)delay,
			    _delayed_work_fn, work);
			queued = true;
		}
	}
	lockmgr(&work->dw_lock, LK_RELEASE);

	return (queued);
}

static int
init_workqueues(void *arg)
{
	system_wq = alloc_workqueue("system_wq", 0, 1);
	system_highpri_wq = alloc_workqueue("system_highpri_wq", WQ_HIGHPRI, 1);
	system_long_wq = alloc_workqueue("system_long_wq", 0, 1);
	system_unbound_wq = alloc_workqueue("system_unbound_wq", WQ_UNBOUND, 1);
	system_power_efficient_wq = alloc_workqueue("system_power_efficient_wq", 0, 1);

	return 0;
}

static int destroy_workqueues(void *arg)
{
	destroy_workqueue(system_wq);
	destroy_workqueue(system_highpri_wq);
	destroy_workqueue(system_long_wq);
	destroy_workqueue(system_unbound_wq);
	destroy_workqueue(system_power_efficient_wq);

	return 0;
}

/* Also handles a partially started queue that was never published. */
static void
stop_workers(struct workqueue_struct *wq)
{
	for (int i = 0; i < wq->num_workers; ++i) {
		struct workqueue_worker *worker = &(*wq->workers)[i];

		lockmgr(&worker->worker_lock, LK_EXCLUSIVE);
		worker->stopping = true;
		wakeup(worker);
		while (worker->worker_thread)
			lksleep(worker, &worker->worker_lock, 0, "wqstop", 0);
		lockmgr(&worker->worker_lock, LK_RELEASE);
		lockuninit(&worker->worker_lock);
	}
	kfree(wq->workers);
	kfree(wq);
}

struct workqueue_struct *
_create_workqueue_common(const char *name, int flags)
{
	struct workqueue_struct *wq;
	int priority, error;

	wq = kmalloc(sizeof(*wq), M_DRM, M_WAITOK | M_ZERO);

	if (flags & WQ_HIGHPRI)
		priority = TDPRI_INT_SUPPORT;
	else
		priority = TDPRI_KERN_DAEMON;

	if (flags & WQ_UNBOUND) {
		wq->num_workers = 1;
	} else {
		wq->num_workers = ncpus;
	}
	wq->workers = kmalloc(sizeof(struct workqueue_worker) * wq->num_workers,
			M_DRM, M_WAITOK | M_ZERO);

	for (int i = 0;i < wq->num_workers; i++) {
		struct workqueue_worker *worker = &(*wq->workers)[i];

		lockinit(&worker->worker_lock, "lwq", 0, 0);
		STAILQ_INIT(&worker->ws_list_head);
		worker->wq = wq;
		if (wq->num_workers > 1) {
			error = lwkt_create(wq_worker_thread, worker,
				    &worker->worker_thread, NULL, TDF_NOSTART, i, "%s/%d", name, i);
		} else {
			error = lwkt_create(wq_worker_thread, worker,
				    &worker->worker_thread, NULL, TDF_NOSTART, -1, "%s", name);
		}
		if (error) {
			kprintf("%s: lwkt_create(%s/%d): error %d",
			    __func__, name, i, error);
			lockuninit(&worker->worker_lock);
			wq->num_workers = i;
			stop_workers(wq);
			return NULL;
		}
		lwkt_setpri_initial(worker->worker_thread, priority);
		lwkt_schedule(worker->worker_thread);
	}

	lockmgr(&live_lock, LK_EXCLUSIVE);
	for (int i = 0; i < wq->num_workers; ++i) {
		struct workqueue_worker *worker = &(*wq->workers)[i];

		SLIST_INSERT_HEAD(WORKER_BUCKET(worker), worker, live_entry);
	}
	lockmgr(&live_lock, LK_RELEASE);
	return wq;
}

/* Callers must quiesce producers and cancel outstanding delayed arms. */
void
destroy_workqueue(struct workqueue_struct *wq)
{
	if (!wq)
		return;
	atomic_add_int(&wq->nr_drainers, 1);
	drain_workqueue(wq);
	lockmgr(&live_lock, LK_EXCLUSIVE);
	for (int i = 0; i < wq->num_workers; ++i) {
		struct workqueue_worker *worker = &(*wq->workers)[i];

		SLIST_REMOVE(WORKER_BUCKET(worker), worker, workqueue_worker,
		    live_entry);
	}
	lockmgr(&live_lock, LK_RELEASE);
	stop_workers(wq);
}

SYSINIT(linux_workqueue_init, SI_SUB_DRIVERS, SI_ORDER_MIDDLE, init_workqueues, NULL);
SYSUNINIT(linux_workqueue_destroy, SI_SUB_DRIVERS, SI_ORDER_MIDDLE, destroy_workqueues, NULL);

/* Run the pending arm now, then wait for the work */
bool
flush_delayed_work(struct delayed_work *dwork)
{
	lockmgr(&dwork->dw_lock, LK_EXCLUSIVE);
	if (dwork->pending) {
		dwork->pending = false;
		callout_cancel(&dwork->timer);
		if (!queue_work(dwork->wq, &dwork->work) &&
		    dwork->work.canceling != 0)
			dwork->suppressed = true;
	}
	lockmgr(&dwork->dw_lock, LK_RELEASE);

	return (flush_work(&dwork->work));
}

/* Wait until the wq becomes empty */
void
drain_workqueue(struct workqueue_struct *wq)
{
	struct workqueue_worker *worker;

	/* queue_work() is refused while any drain is in progress */
	atomic_add_int(&wq->nr_drainers, 1);

	for (int i=0;i < wq->num_workers; i++) {
		worker = &(*wq->workers)[i];

		lockmgr(&worker->worker_lock, LK_EXCLUSIVE);
		while (!STAILQ_EMPTY(&worker->ws_list_head) ||
		    worker->ws_current != NULL)
			lksleep(&worker->ws_current, &worker->worker_lock, 0,
			    "wkdrain", 1);
		lockmgr(&worker->worker_lock, LK_RELEASE);
	}

	atomic_subtract_int(&wq->nr_drainers, 1);
}

bool
work_pending(struct work_struct *work)
{
	/* XXX: is on_queue the only constraint ? */
	return work->on_queue;
}

unsigned int
work_busy(struct work_struct *work)
{
	struct workqueue_worker *worker;
	unsigned int busy;

	worker = lock_owner(work);
	if (!worker)
		return work->on_queue;
	busy = work->on_queue || worker->ws_current == work;
	lockmgr(&worker->worker_lock, LK_RELEASE);
	return busy;
}

static inline void
__flush_work_func(struct work_struct *work)
{
}

void
flush_workqueue(struct workqueue_struct *wq)
{
	struct workqueue_worker *worker;
	struct work_struct *barrier;
	int i;

	barrier = kmalloc(sizeof(*barrier) * wq->num_workers, M_DRM,
	    M_WAITOK | M_ZERO);

	for (i = 0; i < wq->num_workers; i++) {
		INIT_WORK(&barrier[i], __flush_work_func);
		/* The barrier must be queued even while a drain is active */
		_queue_work_worker(wq, &(*wq->workers)[i], &barrier[i], true);
	}

	for (i = 0; i < wq->num_workers; i++) {
		worker = &(*wq->workers)[i];
		lockmgr(&worker->worker_lock, LK_EXCLUSIVE);
		for (;;) {
			if (!barrier[i].on_queue &&
			    worker->ws_current != &barrier[i]) {
				break;
			}
			lksleep(&worker->ws_current, &worker->worker_lock, 0,
			    "flshwq", 1);
		}
		lockmgr(&worker->worker_lock, LK_RELEASE);
	}

	kfree(barrier);
}

/*
 * Wait until a work is done (has been executed)
 * Return true if this function had to wait, and false otherwise
 *
 * A work function that frees its item while another thread is in
 * flush_work() is not supported: this loop re-reads the item after every
 * wakeup, while Linux's __flush_work() does not touch the item after it has
 * queued its barrier.  Keep a flushed item alive until flush_work() returns.
 */
bool
flush_work(struct work_struct *work)
{
	struct workqueue_worker *worker;
	bool ret = false;

	for (;;) {
		worker = lock_owner(work);
		if (!worker)
			break;
		if (!work->on_queue &&
		    worker->ws_current != work) {
			lockmgr(&worker->worker_lock, LK_RELEASE);
			break;
		}
		ret = true;
		wait_on_worker(worker, "flshwrk");
	}

	return (ret);
}

static inline bool
_cancel_work(struct work_struct *work, bool sync_wait)
{
	struct workqueue_worker *worker;
	bool ret;

	ret = false;

	/* The Linux CANCELING state: queue_work() is refused meanwhile */
	atomic_add_rel_int(&work->canceling, 1);
	cpu_ccfence();

	for (;;) {
		worker = lock_owner(work);
		if (!worker)
			break;
		if (work->on_queue) {
			STAILQ_REMOVE(&worker->ws_list_head, work,
				      work_struct, ws_entries);
			work->on_queue = false;
			ret = true;
		}
		if (worker->ws_current != work) {
			work->worker = NULL;
			lockmgr(&worker->worker_lock, LK_RELEASE);
			break;
		}
		if (!sync_wait) {
			lockmgr(&worker->worker_lock, LK_RELEASE);
			break;
		}
		wait_on_worker(worker, "wqcan");
	}

	atomic_subtract_rel_int(&work->canceling, 1);
	return ret;
}

bool
cancel_work(struct work_struct *work)
{
	return _cancel_work(work, false);
}

/*
 * If work was queued, remove it from the queue and return true.
 * If work was not queued, return false.
 * In any case, wait for work to complete or be removed from the workqueue,
 * callers may free associated data structures after this call.
 */
bool
cancel_work_sync(struct work_struct *work)
{
	return _cancel_work(work, true);
}

/* Return true if the timer or the work was pending and was cancelled */
static bool
_cancel_delayed(struct delayed_work *dwork, bool sync_wait)
{
	struct work_struct *work = &dwork->work;
	bool pending, ret;

	atomic_add_rel_int(&work->canceling, 1);
	lockmgr(&dwork->dw_lock, LK_EXCLUSIVE);
	pending = dwork->pending;
	dwork->pending = false;
	/*
	 * Synchronous with the lock held: CANCEL aborts a waiting callback
	 * and overrides a deferred reset.
	 */
	callout_cancel(&dwork->timer);
	lockmgr(&dwork->dw_lock, LK_RELEASE);
	ret = pending;
	if (_cancel_work(work, sync_wait))
		ret = true;
	/*
	 * A queuer that passed the counter check before it was taken can have
	 * armed the timer in the meantime, and a callback whose queue was
	 * refused by the cancel must make it report a pending work.
	 */
	lockmgr(&dwork->dw_lock, LK_EXCLUSIVE);
	if (dwork->pending) {
		dwork->pending = false;
		callout_cancel(&dwork->timer);
		ret = true;
	}
	if (dwork->suppressed) {
		dwork->suppressed = false;
		ret = true;
	}
	lockmgr(&dwork->dw_lock, LK_RELEASE);
	atomic_subtract_rel_int(&work->canceling, 1);

	return (ret);
}

bool
cancel_delayed_work(struct delayed_work *dwork)
{
	return (_cancel_delayed(dwork, false));
}

bool
cancel_delayed_work_sync(struct delayed_work *dwork)
{
	return (_cancel_delayed(dwork, true));
}

bool
delayed_work_pending(struct delayed_work *dw)
{
	bool pending;

	lockmgr(&dw->dw_lock, LK_EXCLUSIVE);
	pending = dw->pending;
	lockmgr(&dw->dw_lock, LK_RELEASE);

	return (pending || work_pending(&dw->work));
}

void
destroy_work_on_stack(struct work_struct *work)
{
}

void
destroy_delayed_work_on_stack(struct delayed_work *work)
{
	callout_terminate(&work->timer);
	lockuninit(&work->dw_lock);
}

static void
rcu_work_rcufn(struct rcu_head *rcu)
{
	struct rcu_work *rwork = container_of(rcu, struct rcu_work, rcu);

	if (!queue_work(rwork->wq, &rwork->work))
		WRITE_ONCE(rwork->wq, NULL);
}

bool
queue_rcu_work(struct workqueue_struct *wq, struct rcu_work *rwork)
{
	if (!atomic_cmpset_ptr(&rwork->wq, NULL, wq))
		return false;
	call_rcu(&rwork->rcu, rcu_work_rcufn);
	return true;
}
