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

typedef struct rcu_elm {
	enum { RCU_NULL, RCU_CALL, RCU_FREE } type;
	int	ticks;
	unsigned long state;
	void	(*func)(struct rcu_head *arg);
	void	*ptr;
} rcu_elm_t;

typedef struct rcu_pcpu {
	rcu_elm_t *elms;
	int	size;
	int	mask;
	unsigned int s;
	unsigned int e;
	unsigned int completed;
	int	running;
	struct callout timer_callout;
} rcu_pcpu_t;

static rcu_pcpu_t *rcupcpu;

/*
 * Count nested readers across CPUs, including readers that migrate or
 * are preempted.  Count and generation share a word so the last unlock
 * cannot publish a grace period after a new reader has entered.  A
 * zero-reader observation suffices even if the next reader starts
 * immediately.  Under continuous overlap this can delay reclamation.
 */
#define RCU_GENERATION (1UL << 32)
static unsigned long reader_state;

void
rcu_read_lock(void)
{
	atomic_add_long(&reader_state, 1);
	cpu_ccfence();
}

void
rcu_read_unlock(void)
{
	unsigned long old, next;

	cpu_ccfence();
	do {
		old = READ_ONCE(reader_state);
		KKASSERT((unsigned int)old != 0);
		next = old - 1;
		if ((unsigned int)next == 0)
			next += RCU_GENERATION;
	} while (!atomic_cmpset_long(&reader_state, old, next));
}

unsigned long
get_state_synchronize_rcu(void)
{
	cpu_mfence();
	return READ_ONCE(reader_state);
}

static bool
grace_complete(unsigned long state)
{
	return (unsigned int)state == 0 ||
	    ((state ^ READ_ONCE(reader_state)) & ~(RCU_GENERATION - 1)) != 0;
}

void
cond_synchronize_rcu(unsigned long state)
{
	while (!grace_complete(state))
		tsleep(&reader_state, 0, "rcusync", 1);
	cpu_mfence();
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
		unsigned int target = READ_ONCE(rcu->e);

		while ((int)(target - READ_ONCE(rcu->completed)) > 0)
			tsleep(rcu, 0, "rcubar", 1);
	}
	cpu_mfence();
}

/*
 * Timer callout (pcpu)
 */
static void
rcu_timer(void *arg)
{
	rcu_pcpu_t *rcu = arg;
	rcu_elm_t elm;
	int delta;

	crit_enter();
	while (rcu->s != rcu->e) {
		elm = rcu->elms[rcu->s & rcu->mask];
		delta = ticks - elm.ticks;	/* 2s compl underflow */
		if (delta < hz || !grace_complete(elm.state))
			break;

		/* A callback can enqueue more work and relocate the array. */
		++rcu->s;
		switch (elm.type) {
		case RCU_NULL:
			break;
		case RCU_CALL:
			elm.func(elm.ptr);
			break;
		case RCU_FREE:
			kfree(elm.ptr);
			break;
		}
		cpu_sfence();
		WRITE_ONCE(rcu->completed, rcu->s);
	}
	if (rcu->s == rcu->e) {
		rcu->running = 0;
	} else {
		callout_reset_bycpu(&rcu->timer_callout, hz / 10, rcu_timer,
				    rcu, mycpuid);
	}
	crit_exit();
}


/*
 * Ping timer callout (pcpu).
 *
 * Must be in critical section.
 */
static void
rcu_ping(rcu_pcpu_t *rcu)
{
	if (rcu->running == 0) {
		rcu->running = 1;
		callout_reset_bycpu(&rcu->timer_callout, hz / 10, rcu_timer,
				    rcu, mycpuid);
	}
}

/*
 * Expand the rcu array for the current cpu
 */
static void
rcu_expand(rcu_pcpu_t *rcu)
{
	rcu_elm_t *oelms;
	rcu_elm_t *nelms;
	int count;
	int nsize;
	int nmask;
	unsigned int n;

	count = rcu->e - rcu->s;	/* note: 2s complement underflow */
	while (unlikely(count == rcu->size)) {
		nsize = count ? count * 2 : 16;
		nelms = kzalloc(nsize * sizeof(*nelms), GFP_KERNEL);
		kprintf("drm: expand RCU cpu %d to %d\n", mycpuid, nsize);
		if (likely(count == rcu->size)) {
			nmask = nsize - 1;
			oelms = rcu->elms;
			n = rcu->s;
			while (n != rcu->e) {
				nelms[n & nmask] = oelms[n & rcu->mask];
				++n;
			}
			rcu->elms = nelms;
			rcu->size = nsize;
			rcu->mask = nmask;
			nelms = oelms;
		}
		if (likely(nelms != NULL))
			kfree(nelms);
		count = rcu->e - rcu->s;
	}
	KKASSERT(count >= 0 && count < rcu->size);
}

void
__kfree_rcu(void *ptr)
{
	rcu_pcpu_t *rcu;
	rcu_elm_t *elm;

	if (unlikely(rcupcpu == NULL)) {
		kfree(ptr);
		return;
	}
	crit_enter();
	rcu = &rcupcpu[mycpuid];
	rcu_expand(rcu);
	elm = &rcu->elms[rcu->e & rcu->mask];
	elm->state = get_state_synchronize_rcu();
	elm->type = RCU_FREE;
	elm->ticks = ticks;
	elm->ptr = ptr;

	cpu_sfence();
	WRITE_ONCE(rcu->e, rcu->e + 1);
	rcu_ping(rcu);
	crit_exit();
}

void
call_rcu(struct rcu_head *head, void (*func)(struct rcu_head *))
{
	rcu_pcpu_t *rcu;
	rcu_elm_t *elm;

	if (unlikely(rcupcpu == NULL)) {
		func(head);
		return;
	}
	crit_enter();
	rcu = &rcupcpu[mycpuid];
	rcu_expand(rcu);
	elm = &rcu->elms[rcu->e & rcu->mask];
	elm->state = get_state_synchronize_rcu();
	elm->type = RCU_CALL;
	elm->ticks = ticks;
	elm->func = func;
	elm->ptr = head;

	cpu_sfence();
	WRITE_ONCE(rcu->e, rcu->e + 1);
	rcu_ping(rcu);
	crit_exit();
}

static int
init_rcu(void *dummy __unused)
{
	int i;

	rcupcpu = kzalloc(ncpus * sizeof(*rcupcpu), GFP_KERNEL);
	for (i = 0; i < ncpus; ++i) {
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
