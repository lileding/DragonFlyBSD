/*
 * Copyright (c) 2020 The DragonFly Project.  All rights reserved.
 *
 * This code is derived from software contributed to The DragonFly Project
 * by Matthew Dillon <dillon@backplane.com>
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 * 3. Neither the name of The DragonFly Project nor the names of its
 *    contributors may be used to endorse or promote products derived
 *    from this software without specific, prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE
 * COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT
 * OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */
/*
 * Batch reclamation on per-CPU callouts.  Elapsed time alone does not
 * establish that pre-existing readers have left their critical sections.
 */
#include <sys/types.h>
#include <sys/errno.h>
#include <sys/kernel.h>
#include <sys/spinlock.h>
#include <sys/spinlock2.h>
#include <linux/gfp.h>
#include <linux/slab.h>
#include <linux/rcupdate.h>
#include <linux/srcu.h>
#include <sys/refcount.h>

#include <machine/atomic.h>

STAILQ_HEAD(rcu_queue, rcu_head);

typedef struct rcu_pcpu {
	struct rcu_queue pending;
	struct rcu_queue waiting;
	unsigned long state;
	unsigned int last_enqueue;
	unsigned int batch_ticks;
	uint64_t submitted;
	uint64_t completed;
	int	running;
	struct callout timer_callout;
} rcu_pcpu_t;

static rcu_pcpu_t *rcupcpu;

/*
 * Only the local CPU touches its reader state.  Ordinary LWKT switches,
 * including sleeps, preserve CPU ownership.  A reader must not explicitly
 * migrate between lock and unlock.  Keep only the accounting in a critical
 * section so an IPIQ request cannot split a count change and its report.
 *
 * CPUs need not be idle together.  Each must reach zero once after its
 * request.  Continuous overlap on a single CPU can still delay a batch.
 */
static struct rcu_reader {
	unsigned int count;
	bool need_qs;
} __cachealign readers[MAXCPU];

/* Even sequences are complete.  Only the last CPU ends an odd sequence. */
static unsigned long grace_seq;
static unsigned int grace_remaining;

static void
rcu_report(void)
{
	if (atomic_fetchadd_int(&grace_remaining, -1) == 1) {
		atomic_add_long(&grace_seq, 1);
		wakeup(&grace_seq);
	}
}

static void
rcu_request(void *arg __unused)
{
	struct rcu_reader *r;

	/* lwkt_send_ipiq() calls us directly on the sending CPU. */
	crit_enter();
	r = &readers[mycpuid];
	KKASSERT(!r->need_qs);
	if (r->count)
		r->need_qs = true;
	else
		rcu_report();
	crit_exit();
}

void
rcu_read_lock(void)
{
	crit_enter();
	++readers[mycpuid].count;
	crit_exit();
}

void
rcu_read_unlock(void)
{
	struct rcu_reader *r;

	crit_enter();
	r = &readers[mycpuid];
	KKASSERT(r->count != 0);
	if (--r->count == 0 && r->need_qs) {
		r->need_qs = false;
		rcu_report();
	}
	crit_exit();
}

unsigned long
get_state_synchronize_rcu(void)
{
	cpu_mfence();
	/* A round already in flight may have polled a CPU before the unlink. */
	return (READ_ONCE(grace_seq) + 3) & ~1UL;
}

/* Start rounds on demand.  Snapshots alone (e.g. i915 requests) send no IPIs. */
static bool
rcu_poll_grace(unsigned long state)
{
	unsigned long seq = READ_ONCE(grace_seq);

	if ((long)(seq - state) < 0 && !(seq & 1) &&
	    atomic_cmpset_long(&grace_seq, seq, seq + 1)) {
		/* Publish the full count before even the first local reply. */
		grace_remaining = ncpus;
		for (int i = 0; i < ncpus; ++i)
			lwkt_send_ipiq(globaldata_find(i), rcu_request, NULL);
	}
	if ((long)(READ_ONCE(grace_seq) - state) < 0)
		return false;
	cpu_mfence();
	return true;
}

void
cond_synchronize_rcu(unsigned long state)
{
	unsigned long seq;

	while (!rcu_poll_grace(state)) {
		tsleep_interlock(&grace_seq, 0);
		seq = READ_ONCE(grace_seq);
		if ((seq & 1) && (long)(seq - state) < 0)
			tsleep(&grace_seq, PINTERLOCKED, "rcusync", 0);
	}
}

void
synchronize_rcu(void)
{
	cond_synchronize_rcu(get_state_synchronize_rcu());
}

/* Wait for callback return, not just dequeue.  New submissions need
 * not finish, including callbacks enqueued by the callbacks we await. */
void
rcu_barrier(void)
{
	if (!rcupcpu)
		return;
	cpu_mfence();
	for (int i = 0; i < ncpus; ++i) {
		rcu_pcpu_t *rcu = &rcupcpu[i];
		uint64_t target = READ_ONCE(rcu->submitted);

		while ((int64_t)(target - READ_ONCE(rcu->completed)) > 0)
			tsleep(rcu, 0, "rcubar", 1);
	}
	cpu_mfence();
}

/*
 * Only the owning CPU touches the queues, in a critical section. Freeze a
 * batch before requesting a grace period. Its youngest entry must also have
 * aged for a second. Later arrivals cannot extend this batch's wait.
 */
static void
rcu_timer(void *arg)
{
	rcu_pcpu_t *rcu = arg;
	struct rcu_head *head;

	crit_enter();
	if (STAILQ_EMPTY(&rcu->waiting) && !STAILQ_EMPTY(&rcu->pending)) {
		STAILQ_CONCAT(&rcu->waiting, &rcu->pending);
		rcu->batch_ticks = rcu->last_enqueue;
		rcu->state = get_state_synchronize_rcu();
	}
	if (!STAILQ_EMPTY(&rcu->waiting) && rcu_poll_grace(rcu->state) &&
	    (unsigned int)ticks - rcu->batch_ticks >= hz) {
		while ((head = STAILQ_FIRST(&rcu->waiting)) != NULL) {
			/* The callback can free or requeue this very head. */
			STAILQ_REMOVE_HEAD(&rcu->waiting, entry);
			head->func(head);
			cpu_sfence();
			WRITE_ONCE(rcu->completed, rcu->completed + 1);
		}
	}
	if (STAILQ_EMPTY(&rcu->waiting) && STAILQ_EMPTY(&rcu->pending))
		rcu->running = 0;
	else
		callout_reset_bycpu(&rcu->timer_callout, hz / 10, rcu_timer,
		    rcu, mycpuid);
	crit_exit();
}

void
call_rcu(struct rcu_head *head, void (*func)(struct rcu_head *))
{
	rcu_pcpu_t *rcu;

	if (unlikely(rcupcpu == NULL)) {
		func(head);
		return;
	}
	crit_enter();
	rcu = &rcupcpu[mycpuid];
	head->func = func;
	STAILQ_INSERT_TAIL(&rcu->pending, head, entry);
	rcu->last_enqueue = ticks;
	cpu_sfence();
	WRITE_ONCE(rcu->submitted, rcu->submitted + 1);
	if (!rcu->running) {
		rcu->running = 1;
		callout_reset_bycpu(&rcu->timer_callout, hz / 10, rcu_timer,
		    rcu, mycpuid);
	}
	crit_exit();
}

static void
rcu_free(struct rcu_head *head)
{
	kfree(head->free_ptr);
}

void
__kfree_rcu(void *ptr, struct rcu_head *head)
{
	head->free_ptr = ptr;
	call_rcu(head, rcu_free);
}

static int
init_rcu(void *dummy __unused)
{
	int i;

	rcupcpu = kzalloc(ncpus * sizeof(*rcupcpu), GFP_KERNEL);
	for (i = 0; i < ncpus; ++i) {
		STAILQ_INIT(&rcupcpu[i].pending);
		STAILQ_INIT(&rcupcpu[i].waiting);
		callout_init_mp(&rcupcpu[i].timer_callout);
	}
	return 0;
}

SYSINIT(linux_rcu_init, SI_SUB_DRIVERS, SI_ORDER_MIDDLE, init_rcu, NULL);

int
init_srcu_struct(struct srcu_struct *s)
{
	lockinit(&s->sync, "srcusync", 0, 0);
	spin_init(&s->guard, "srcu");
	refcount_init(&s->readers[0], 0);
	refcount_init(&s->readers[1], 0);
	s->current_idx = 0;
	return 0;
}

void
cleanup_srcu_struct(struct srcu_struct *s)
{
	KKASSERT(!s->readers[0] && !s->readers[1]);
	spin_uninit(&s->guard);
	lockuninit(&s->sync);
}

int
srcu_read_lock(struct srcu_struct *s)
{
	int idx;

	/* Publish the reference before a concurrent flip can drain this bank. */
	spin_lock(&s->guard);
	idx = s->current_idx;
	refcount_acquire(&s->readers[idx]);
	spin_unlock(&s->guard);
	return idx;
}

void
srcu_read_unlock(struct srcu_struct *s, int idx)
{
	refcount_release_wakeup(&s->readers[idx]);
}

void
synchronize_srcu_expedited(struct srcu_struct *s)
{
	int old;

	lockmgr(&s->sync, LK_EXCLUSIVE);
	spin_lock(&s->guard);
	old = s->current_idx;
	s->current_idx ^= 1;
	spin_unlock(&s->guard);
	/* New readers, including nested ones, cannot prolong this wait. */
	refcount_wait(&s->readers[old], "srcu");
	lockmgr(&s->sync, LK_RELEASE);
}
