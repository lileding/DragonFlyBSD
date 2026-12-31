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
#include <sys/refcount.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <linux/jiffies.h>
#include <linux/irq_work.h>

struct workqueue_struct *system_wq;
struct workqueue_struct *system_highpri_wq;
struct workqueue_struct *system_long_wq;
struct workqueue_struct *system_unbound_wq;
struct workqueue_struct *system_power_efficient_wq;
static struct workqueue_struct *irq_wq;

/*
 * A callback can free its work before returning.  Keep running state on
 * the worker instead.  A new submission joins the destination FIFO at
 * once but cannot run until the previous invocation retires.
 */
struct wq_worker {
	struct workqueue_struct *queue;
	struct workqueue_struct *successor;
	LIST_ENTRY(wq_worker) active;
	struct thread *thread;
	uint64_t ticket;
	bool canceling;
};

struct workqueue_struct {
	STAILQ_HEAD(, work_struct) pending;
	int width;
	int draining;
	int rcu_pending;
	bool stopping;
	volatile u_int live;
	struct wq_worker workers[];
};

/*
 * One interlock covers cross-queue handoffs.  Never sleep for a callback
 * with it held.  Use tickets instead of work addresses so INIT_WORK at
 * a recycled address cannot inherit an old invocation or its waiters.
 */
static struct spinlock work_lock = SPINLOCK_INITIALIZER(work_lock, "workq");
static uint64_t sequence;
static LIST_HEAD(, wq_worker) running[128];
#define RUNNING(id) (&running[(id) % nitems(running)])

struct work_wait {
	LIST_ENTRY(work_wait) link;
	uint64_t running;
	uint64_t pending;
};
static LIST_HEAD(, work_wait) waiters;
static unsigned int queue_waiters;

static struct wq_worker *
lookup(uint64_t ticket)
{
	struct wq_worker *c;

	if (ticket != 0) {
		LIST_FOREACH(c, RUNNING(ticket), active) {
			if (c->ticket == ticket)
				return c;
		}
	}
	return NULL;
}

static void
wake_worker(struct workqueue_struct *wq)
{
	if (wq)
		wakeup_one(wq);
}

/* A waiter can cover both a running invocation and a queued successor. */
static bool
retire(uint64_t ticket)
{
	struct work_wait *w;
	bool notify = queue_waiters != 0;

	LIST_FOREACH(w, &waiters, link) {
		if (w->pending == ticket)
			w->pending = 0;
		if (w->running == ticket)
			w->running = 0;
		if (!w->running && !w->pending)
			notify = true;
	}
	return notify;
}

static void
worker_thread(void *arg)
{
	struct wq_worker *c = arg;
	struct workqueue_struct *wq = c->queue, *successor;
	struct work_struct *work;
	bool more, notify;

	spin_lock(&work_lock);
	while (!wq->stopping) {
		STAILQ_FOREACH(work, &wq->pending, ws_entries) {
			if (!lookup(work->last))
				break;
			/* Ordered queues cannot bypass a blocked head. */
			if (wq->width == 1) {
				work = NULL;
				break;
			}
		}
		if (!work) {
			ssleep(wq, &work_lock, 0, "wqidle", 0);
			continue;
		}
		STAILQ_REMOVE(&wq->pending, work, work_struct, ws_entries);
		work->pending = NULL;
		work->last = c->ticket = work->ticket;
		LIST_INSERT_HEAD(RUNNING(c->ticket), c, active);
		more = !STAILQ_EMPTY(&wq->pending);
		spin_unlock(&work_lock);

		if (more)
			wakeup_one(wq);
		work->func(work);

		/* Only the worker is still ours. */
		spin_lock(&work_lock);
		LIST_REMOVE(c, active);
		notify = retire(c->ticket);
		successor = c->successor;
		c->successor = NULL;
		c->ticket = 0;
		c->canceling = false;
		spin_unlock(&work_lock);
		if (successor && successor != wq)
			wakeup_one(successor);
		if (notify)
			wakeup(&waiters);
		lwkt_yield();
		spin_lock(&work_lock);
	}
	spin_unlock(&work_lock);
	refcount_release_wakeup(&wq->live);
	lwkt_exit();
}

static void
stop_workers(struct workqueue_struct *wq)
{
	spin_lock(&work_lock);
	wq->stopping = true;
	spin_unlock(&work_lock);
	wakeup(wq);
	refcount_wait(&wq->live, "wqstop");
	kfree(wq);
}

static bool
admit(struct workqueue_struct *wq)
{
	int i;

	if (wq->stopping)
		return false;
	if (!wq->draining)
		return true;
	/* A drain admits chains initiated by the queue's own callbacks. */
	for (i = 0; i < wq->width; ++i)
		if (wq->workers[i].ticket && wq->workers[i].thread == curthread)
			return true;
	return false;
}

/* Called with work_lock held.  The caller checked admission to the queue. */
static bool
enqueue(struct workqueue_struct *wq, struct work_struct *work,
    struct workqueue_struct **next)
{
	struct wq_worker *prev = lookup(work->last);

	if (work->pending || (prev && prev->canceling))
		return false;
	work->pending = wq;
	work->ticket = ++sequence;
	STAILQ_INSERT_TAIL(&wq->pending, work, ws_entries);
	if (prev)
		prev->successor = wq;
	else
		*next = wq;
	return true;
}

bool
queue_work(struct workqueue_struct *wq, struct work_struct *work)
{
	struct workqueue_struct *next = NULL;
	bool accepted;

	spin_lock(&work_lock);
	accepted = admit(wq) && enqueue(wq, work, &next);
	spin_unlock(&work_lock);
	wake_worker(next);
	return accepted;
}

struct workqueue_struct *
_create_workqueue_common(const char *name, int flags)
{
	return _alloc_workqueue(name, flags, 1);
}

struct workqueue_struct *
_alloc_workqueue(const char *name, int flags, int max_active)
{
	struct workqueue_struct *wq;
	int priority = (flags & WQ_HIGHPRI) ? TDPRI_INT_SUPPORT : TDPRI_KERN_DAEMON;
	int width = (flags & WQ_UNBOUND) ? 1 : ncpus;
	int i;

	if ((flags & WQ_UNBOUND) && max_active > 0)
		width = max_active;
	wq = kmalloc(sizeof(*wq) + width * sizeof(struct wq_worker),
	    M_DRM, M_WAITOK | M_ZERO);
	wq->width = width;
	STAILQ_INIT(&wq->pending);
	for (i = 0; i < width; ++i) {
		struct wq_worker *c = &wq->workers[i];

		c->queue = wq;
		if (lwkt_create(worker_thread, c, &c->thread, NULL, TDF_NOSTART,
		    width > 1 ? i % ncpus : -1, "%s/%d", name, i)) {
			stop_workers(wq);
			return NULL;
		}
		lwkt_setpri_initial(c->thread, priority);
		refcount_acquire(&wq->live);
		lwkt_schedule(c->thread);
	}
	return wq;
}

static bool
outstanding(struct workqueue_struct *wq, uint64_t cutoff)
{
	struct work_struct *work;
	int i;

	work = STAILQ_FIRST(&wq->pending);
	if (work && work->ticket <= cutoff)
		return true;
	for (i = 0; i < wq->width; ++i) {
		uint64_t ticket = wq->workers[i].ticket;

		if (ticket && ticket <= cutoff)
			return true;
	}
	return false;
}

void
flush_workqueue(struct workqueue_struct *wq)
{
	uint64_t cutoff;

	spin_lock(&work_lock);
	cutoff = sequence;
	++queue_waiters;
	while (outstanding(wq, cutoff))
		ssleep(&waiters, &work_lock, 0, "flshwq", 0);
	--queue_waiters;
	spin_unlock(&work_lock);
}

void
drain_workqueue(struct workqueue_struct *wq)
{
	spin_lock(&work_lock);
	++wq->draining;
	++queue_waiters;
	while (wq->rcu_pending || outstanding(wq, sequence))
		ssleep(&waiters, &work_lock, 0, "wkdrain", 0);
	--queue_waiters;
	--wq->draining;
	spin_unlock(&work_lock);
}

/* Stop external producers and cancel delayed timers before destruction. */
void
destroy_workqueue(struct workqueue_struct *wq)
{
	if (wq) {
		drain_workqueue(wq);
		stop_workers(wq);
	}
}

bool
work_pending(struct work_struct *work)
{
	return READ_ONCE(work->pending) != NULL;
}

unsigned int
work_busy(struct work_struct *work)
{
	bool busy;

	spin_lock(&work_lock);
	busy = work->pending || lookup(work->last);
	spin_unlock(&work_lock);
	return busy;
}

/* Capture the two tickets while the caller still owns the work.  After
 * dropping the interlock, a callback may already have freed the object. */
static void
snapshot(struct work_struct *work, struct work_wait *w)
{
	w->running = lookup(work->last) ? work->last : 0;
	w->pending = work->pending ? work->ticket : 0;
	if (w->running || w->pending)
		LIST_INSERT_HEAD(&waiters, w, link);
}

static void
join_work(struct work_wait *w)
{
	spin_lock(&work_lock);
	while (w->running || w->pending)
		ssleep(&waiters, &work_lock, 0, "flshwrk", 0);
	LIST_REMOVE(w, link);
	spin_unlock(&work_lock);
}

bool
flush_work(struct work_struct *work)
{
	struct work_wait w;
	bool wait;

	spin_lock(&work_lock);
	snapshot(work, &w);
	wait = w.running || w.pending;
	spin_unlock(&work_lock);
	if (wait)
		join_work(&w);
	return wait;
}

/*
 * A synchronous cancel or flush may be the owner's last use of dw,
 * even if the timer has already fired.  Drop the allocation under
 * dw_lock.  Reinitialization is lazy and allows a later requeue.
 */
static void
reset_delayed_timer(struct delayed_work *dw)
{
	callout_terminate(&dw->timer);
	callout_init_lk(&dw->timer, &dw->dw_lock);
}

static bool
cancel_item(struct work_struct *work, struct delayed_work *dw, bool sync)
{
	struct workqueue_struct *wq;
	struct work_wait w;
	struct wq_worker *c;
	struct workqueue_struct *next = NULL;
	bool canceled = false, notify = false, wait = false;

	if (dw) {
		lockmgr(&dw->dw_lock, LK_EXCLUSIVE);
		canceled = dw->pending;
		dw->pending = false;
		if (sync)
			reset_delayed_timer(dw);
		else
			callout_cancel(&dw->timer);
	}
	spin_lock(&work_lock);
	c = lookup(work->last);
	wq = work->pending;
	if (wq) {
		STAILQ_REMOVE(&wq->pending, work, work_struct, ws_entries);
		work->pending = NULL;
		if (c)
			c->successor = NULL;
		notify = retire(work->ticket);
		next = wq;
		canceled = true;
	}
	if (sync && c) {
		c->canceling = true;
		snapshot(work, &w);
		wait = true;
	}
	spin_unlock(&work_lock);
	if (dw)
		lockmgr(&dw->dw_lock, LK_RELEASE);
	wake_worker(next);
	if (notify)
		wakeup(&waiters);
	if (wait)
		join_work(&w);
	return canceled;
}

bool
cancel_work(struct work_struct *work)
{
	return cancel_item(work, NULL, false);
}

bool
cancel_work_sync(struct work_struct *work)
{
	return cancel_item(work, NULL, true);
}

/* The lock-aided callout serializes expiry with cancellation and rearming.
 * Acquire dw_lock before work_lock, and release both before waiting. */
static void
delayed_expire(void *arg)
{
	struct delayed_work *dw = arg;
	unsigned long now = jiffies;

	if (!dw->pending)
		return;
	if (time_before(now, dw->expires)) {
		callout_reset(&dw->timer, (int)(dw->expires - now),
		    delayed_expire, dw);
		return;
	}
	dw->pending = false;
	queue_work(dw->wq, &dw->work);
}

bool
queue_delayed_work(struct workqueue_struct *wq, struct delayed_work *dw,
    unsigned long delay)
{
	struct wq_worker *c;
	struct workqueue_struct *next = NULL;
	bool accepted = false;

	if (delay > INT_MAX)
		delay = INT_MAX;
	lockmgr(&dw->dw_lock, LK_EXCLUSIVE);
	spin_lock(&work_lock);
	c = lookup(dw->work.last);
	if (!dw->pending && !dw->work.pending && !(c && c->canceling) &&
	    admit(wq)) {
		if (delay == 0) {
			accepted = enqueue(wq, &dw->work, &next);
		} else {
			dw->wq = wq;
			dw->expires = jiffies + delay;
			dw->pending = true;
			accepted = true;
		}
	}
	spin_unlock(&work_lock);
	if (accepted && delay)
		callout_reset(&dw->timer, (int)delay, delayed_expire, dw);
	lockmgr(&dw->dw_lock, LK_RELEASE);
	wake_worker(next);
	return accepted;
}

/*
 * Change a delayed work deadline as one operation.  The dw_lock protects the
 * callout and the delayed-work state.  work_lock protects the queue and
 * ticket state.  Keep this order consistent with queue_delayed_work() and
 * cancel_item(), and wake workers only after both locks are released.
 */
bool
mod_delayed_work(struct workqueue_struct *wq, struct delayed_work *dw,
    unsigned long delay)
{
	struct work_struct *work = &dw->work;
	struct workqueue_struct *old_wq;
	struct wq_worker *c;
	struct workqueue_struct *next = NULL, *other = NULL;
	bool pending, accepted = false, notify = false;

	if (delay > INT_MAX)
		delay = INT_MAX;
	lockmgr(&dw->dw_lock, LK_EXCLUSIVE);

	if (dw->pending)
		callout_cancel(&dw->timer);

	spin_lock(&work_lock);
	c = lookup(work->last);
	old_wq = work->pending;
	/* A worker can take a queued item until we hold work_lock. */
	pending = dw->pending || old_wq != NULL;
	dw->pending = false;
	if (old_wq != NULL) {
		STAILQ_REMOVE(&old_wq->pending, work, work_struct, ws_entries);
		work->pending = NULL;
		if (c != NULL)
			c->successor = NULL;
		notify = retire(work->ticket);
		next = old_wq;
	}

	if (!(c != NULL && c->canceling) && admit(wq)) {
		if (delay == 0) {
			accepted = enqueue(wq, work, &other);
		} else {
			dw->wq = wq;
			dw->expires = jiffies + delay;
			dw->pending = true;
			accepted = true;
		}
	}
	spin_unlock(&work_lock);
	if (accepted && delay)
		callout_reset(&dw->timer, (int)delay, delayed_expire, dw);
	lockmgr(&dw->dw_lock, LK_RELEASE);
	wake_worker(next);
	wake_worker(other);
	if (notify)
		wakeup(&waiters);
	return pending;
}

bool
flush_delayed_work(struct delayed_work *dw)
{
	struct workqueue_struct *next = NULL;
	struct work_wait w;
	bool wait, armed;

	lockmgr(&dw->dw_lock, LK_EXCLUSIVE);
	armed = dw->pending;
	dw->pending = false;
	reset_delayed_timer(dw);
	spin_lock(&work_lock);
	if (armed && admit(dw->wq))
		enqueue(dw->wq, &dw->work, &next);
	snapshot(&dw->work, &w);
	wait = w.running || w.pending;
	spin_unlock(&work_lock);
	lockmgr(&dw->dw_lock, LK_RELEASE);
	wake_worker(next);
	if (wait)
		join_work(&w);
	return wait;
}

bool
cancel_delayed_work(struct delayed_work *dw)
{
	return cancel_item(&dw->work, dw, false);
}

bool
cancel_delayed_work_sync(struct delayed_work *dw)
{
	return cancel_item(&dw->work, dw, true);
}

bool
delayed_work_pending(struct delayed_work *dw)
{
	bool pending;

	lockmgr(&dw->dw_lock, LK_EXCLUSIVE);
	pending = dw->pending || work_pending(&dw->work);
	lockmgr(&dw->dw_lock, LK_RELEASE);
	return pending;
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

/* Count accepted grace-period callbacks until they enter the FIFO. */
static void
rcu_ready(struct rcu_head *head)
{
	struct rcu_work *rw = container_of(head, struct rcu_work, rcu);
	struct workqueue_struct *next = NULL;
	struct workqueue_struct *wq;
	bool notify;

	spin_lock(&work_lock);
	wq = rw->wq;
	--wq->rcu_pending;
	if (!enqueue(wq, &rw->work, &next))
		WRITE_ONCE(rw->wq, NULL);
	notify = queue_waiters != 0;
	spin_unlock(&work_lock);
	wake_worker(next);
	if (notify)
		wakeup(&waiters);
}

bool
queue_rcu_work(struct workqueue_struct *wq, struct rcu_work *rw)
{
	spin_lock(&work_lock);
	if (!admit(wq) || !atomic_cmpset_ptr(&rw->wq, NULL, wq)) {
		spin_unlock(&work_lock);
		return false;
	}
	++wq->rcu_pending;
	spin_unlock(&work_lock);
	call_rcu(&rw->rcu, rcu_ready);
	return true;
}

/* Fence producers need slots even if every system_highpri_wq worker waits. */
bool
irq_work_queue(struct irq_work *work)
{
	return queue_work(irq_wq, &work->ws);
}

static int
init_workqueues(void *arg)
{
	irq_wq = alloc_workqueue("drm_irq", WQ_HIGHPRI, 0);
	system_wq = alloc_workqueue("system_wq", 0, 0);
	system_highpri_wq = alloc_workqueue("system_highpri_wq", WQ_HIGHPRI, 0);
	system_long_wq = alloc_workqueue("system_long_wq", 0, 0);
	system_unbound_wq = alloc_workqueue("system_unbound_wq", WQ_UNBOUND,
	    WQ_UNBOUND_MAX_ACTIVE);
	system_power_efficient_wq = alloc_workqueue("system_power_efficient_wq", 0, 0);

	return 0;
}

static int
destroy_workqueues(void *arg)
{
	destroy_workqueue(system_wq);
	destroy_workqueue(system_highpri_wq);
	destroy_workqueue(system_long_wq);
	destroy_workqueue(system_unbound_wq);
	destroy_workqueue(system_power_efficient_wq);
	destroy_workqueue(irq_wq);

	return 0;
}

SYSINIT(linux_workqueue_init, SI_SUB_DRIVERS, SI_ORDER_MIDDLE, init_workqueues, NULL);
SYSUNINIT(linux_workqueue_destroy, SI_SUB_DRIVERS, SI_ORDER_MIDDLE, destroy_workqueues, NULL);
