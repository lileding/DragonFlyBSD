/*
 * Copyright (c) 2020 François Tigeot <ftigeot@wolfpond.org>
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

#include <linux/interrupt.h>
#include <linux/slab.h>

#include <sys/kthread.h>

/*
 * A single LWKT worker services both queues, preferring high priority.
 * Disabled or busy tasklets stay queued until enable or unlock wakes it.
 */
static struct lock tasklet_lock = LOCK_INITIALIZER("dltll", 0, LK_CANRECURSE);
static struct thread *tasklet_td;
static STAILQ_HEAD(tasklet_queue, tasklet_struct) tlist =
    STAILQ_HEAD_INITIALIZER(tlist), tlist_hi = STAILQ_HEAD_INITIALIZER(tlist_hi);

/* Remove the entry before dropping the lock. A running callback may
 * schedule another pass, and kill must never leave a stale list entry. */
static struct tasklet_struct *
tasklet_take(struct tasklet_queue *queue)
{
	struct tasklet_struct *t;

	STAILQ_FOREACH(t, queue, link) {
		if (atomic_read(&t->count) || !tasklet_trylock(t))
			continue;
		STAILQ_REMOVE(queue, t, tasklet_struct, link);
		clear_bit(TASKLET_STATE_SCHED, &t->state);
		return t;
	}
	return NULL;
}

static void
tasklet_runner(void *arg)
{
	struct tasklet_struct *t;

	lockmgr(&tasklet_lock, LK_EXCLUSIVE);
	for (;;) {
		t = tasklet_take(&tlist_hi);
		if (!t)
			t = tasklet_take(&tlist);
		if (!t) {
			lksleep(&tasklet_td, &tasklet_lock, 0, "tkidle", 0);
			continue;
		}
		lockmgr(&tasklet_lock, LK_RELEASE);
		if (t->callback)
			t->callback(t);
		else if (t->func)
			t->func(t->data);
		tasklet_unlock(t);
		lockmgr(&tasklet_lock, LK_EXCLUSIVE);
	}
}

void
tasklet_init(struct tasklet_struct *t, void (*func)(unsigned long),
    unsigned long data)
{
	t->state = 0;
	t->func = func;
	t->callback = NULL;
	t->data = data;
	atomic_set(&t->count, 0);
}

void
tasklet_setup(struct tasklet_struct *t, void (*callback)(struct tasklet_struct *))
{
	tasklet_init(t, NULL, 0);
	t->callback = callback;
}

static void
tasklet_enqueue(struct tasklet_struct *t, struct tasklet_queue *queue)
{
	lockmgr(&tasklet_lock, LK_EXCLUSIVE);
	if (!test_bit(TASKLET_IS_DYING, &t->state) &&
	    !test_and_set_bit(TASKLET_STATE_SCHED, &t->state))
		STAILQ_INSERT_TAIL(queue, t, link);
	/* i915 also kicks an already queued tasklet after enabling it. */
	if (!atomic_read(&t->count) && test_bit(TASKLET_STATE_SCHED, &t->state))
		wakeup(&tasklet_td);
	lockmgr(&tasklet_lock, LK_RELEASE);
}

void
tasklet_schedule(struct tasklet_struct *t)
{
	tasklet_enqueue(t, &tlist);
}

void
tasklet_hi_schedule(struct tasklet_struct *t)
{
	tasklet_enqueue(t, &tlist_hi);
}

void
tasklet_kill(struct tasklet_struct *t)
{
	lockmgr(&tasklet_lock, LK_EXCLUSIVE);
	set_bit(TASKLET_IS_DYING, &t->state);
	while (test_bit(TASKLET_STATE_SCHED, &t->state) ||
	    test_bit(TASKLET_STATE_RUN, &t->state)) {
		if (atomic_read(&t->count) &&
		    test_and_clear_bit(TASKLET_STATE_SCHED, &t->state)) {
			struct tasklet_struct *it;

			STAILQ_FOREACH(it, &tlist, link)
				if (it == t)
					break;
			if (it)
				STAILQ_REMOVE(&tlist, t, tasklet_struct, link);
			else
				STAILQ_REMOVE(&tlist_hi, t, tasklet_struct, link);
			continue;
		}
		lksleep(t, &tasklet_lock, 0, "tkdrain", 1);
	}
	clear_bit(TASKLET_IS_DYING, &t->state);
	lockmgr(&tasklet_lock, LK_RELEASE);
}

int
tasklet_trylock(struct tasklet_struct *t)
{
	return !test_and_set_bit(TASKLET_STATE_RUN, &t->state);
}

void
tasklet_unlock(struct tasklet_struct *t)
{
	lockmgr(&tasklet_lock, LK_EXCLUSIVE);
	clear_bit(TASKLET_STATE_RUN, &t->state);
	if (test_bit(TASKLET_STATE_SCHED, &t->state))
		wakeup(&tasklet_td);
	wakeup(t);
	lockmgr(&tasklet_lock, LK_RELEASE);
}

bool
tasklet_enable(struct tasklet_struct *t)
{
	bool enabled;

	lockmgr(&tasklet_lock, LK_EXCLUSIVE);
	enabled = atomic_dec_and_test(&t->count);
	if (enabled && test_bit(TASKLET_STATE_SCHED, &t->state))
		wakeup(&tasklet_td);
	lockmgr(&tasklet_lock, LK_RELEASE);
	return enabled;
}

void
tasklet_unlock_wait(struct tasklet_struct *t)
{
	lockmgr(&tasklet_lock, LK_EXCLUSIVE);
	while (test_bit(TASKLET_STATE_RUN, &t->state))
		lksleep(t, &tasklet_lock, 0, "tletunlock", 0);
	lockmgr(&tasklet_lock, LK_RELEASE);
}

static int init_tasklets(void *arg)
{
	kthread_create(tasklet_runner, NULL, &tasklet_td, "tasklet_runner");

	return 0;
}

SYSINIT(linux_tasklet_init, SI_SUB_DRIVERS, SI_ORDER_MIDDLE, init_tasklets, NULL);
