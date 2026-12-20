#define _LINUX_HRTIMER_IMPL_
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

#include <linux/hrtimer.h>
#include <linux/bug.h>

#include <sys/systimer.h>
#include <sys/taskqueue.h>
#include <sys/thread2.h>

static void
__hrtimer_function(systimer_t info, int in_ipi, struct intrframe *frame)
{
	struct hrtimer *timer = info->data;
	struct taskqueue *tq = taskqueue_thread[mycpuid];

	BUG_ON(taskqueue_enqueue(tq, &timer->task) != 0);
}

static void
__hrtimer_task(void *arg, int pending)
{
	struct hrtimer *timer = arg;
	enum hrtimer_restart restart;

	lwkt_gettoken(&timer->timer_token);
	timer->running = true;
	if (timer->cancel) {
		timer->running = false;
		timer->active = false;
		goto done;
	}
	lwkt_reltoken(&timer->timer_token);
	KKASSERT(timer->function != NULL);
	restart = timer->function(timer);
	lwkt_gettoken(&timer->timer_token);
	timer->running = false;
	timer->active = false;
	if (!timer->cancel && restart == HRTIMER_RESTART) {
		KKASSERT(timer->is_rel);
		timer->active = true;
		systimer_init_oneshot(&timer->st, __hrtimer_function,
		    timer, timer->timeout_us);
	}
done:
	lwkt_reltoken(&timer->timer_token);
}

void hrtimer_init(struct hrtimer *timer, clockid_t clock_id,
			   enum hrtimer_mode mode)
{
	BUG_ON(clock_id != CLOCK_MONOTONIC);

	memset(timer, 0, sizeof(struct hrtimer));
	timer->clock_id = clock_id;
	timer->ht_mode = mode;
	timer->active = false;
	timer->running = false;
	timer->cancel = false;
	TASK_INIT(&timer->task, 1, __hrtimer_task, timer);
	lwkt_token_init(&timer->timer_token, "timer token");
}

void
hrtimer_start_range_ns(struct hrtimer *timer, ktime_t tim,
		       u64 range_ns, const enum hrtimer_mode mode)
{
	if (mode == HRTIMER_MODE_ABS) {
		struct timespec ts;
		ktime_t curtime;

		timer->is_rel = false;
		nanouptime(&ts);
		curtime = ts.tv_sec * 1000000000 + ts.tv_nsec;
		if (curtime > tim)
			timer->timeout_us = 500;
		else
			timer->timeout_us = (tim - curtime) / 1000;
	} else {
		timer->timeout_us = tim / 1000;
		timer->is_rel = true;
	}
	/* Prevent arbitrarily short timeouts from being scheduled. */
	timer->timeout_us = max(500, timer->timeout_us);

	lwkt_gettoken(&timer->timer_token);

	timer->cancel = false;
	timer->running = false;
	timer->active = true;
	systimer_init_oneshot(&timer->st, __hrtimer_function, timer,
	    timer->timeout_us);

	lwkt_reltoken(&timer->timer_token);
}

/*
 * Only the owning CPU may dequeue a systimer.  A short IPI avoids moving
 * the caller (and dropping its token) in the non-sleeping try path.
 */
static void
hrtimer_disarm(void *arg)
{
	struct systimer **st = arg;

	if (mycpu->gd_systimer_inprog == *st)
		return;		/* The interrupt is handing off to the task. */
	systimer_del(*st);
	*st = NULL;
}

/* Called with timer_token held. Never wait for the callback here. */
static int
hrtimer_try_cancel_locked(struct hrtimer *timer)
{
	struct systimer *st = &timer->st;
	struct globaldata *gd;
	int seq;

	if (!timer->active)
		return 0;
	if (timer->running)
		return -1;

	gd = st->gd;
	crit_enter();
	seq = lwkt_send_ipiq(gd, hrtimer_disarm, &st);
	lwkt_wait_ipiq(gd, seq);
	crit_exit();
	if (st || taskqueue_cancel(taskqueue_thread[gd->gd_cpuid],
	    &timer->task, NULL))
		return -1;
	timer->active = false;
	return 1;
}

int
hrtimer_try_to_cancel(struct hrtimer *timer)
{
	int ret;

	if (!lwkt_trytoken(&timer->timer_token))
		return -1;
	ret = hrtimer_try_cancel_locked(timer);
	lwkt_reltoken(&timer->timer_token);
	return ret;
}

int
hrtimer_cancel(struct hrtimer *timer)
{
	struct taskqueue *tq;
	int active;

	lwkt_gettoken(&timer->timer_token);
	active = timer->active;
	while (hrtimer_try_cancel_locked(timer) < 0) {
		timer->cancel = true;	/* Suppress restart while draining. */
		tq = taskqueue_thread[timer->st.gd->gd_cpuid];
		lwkt_reltoken(&timer->timer_token);
		taskqueue_drain(tq, &timer->task);
		lwkt_gettoken(&timer->timer_token);
	}
	lwkt_reltoken(&timer->timer_token);
	return active;
}

/* Returns non-zero if the timer is queued or running */
bool
hrtimer_active(const struct hrtimer *const_timer)
{
	bool ret;
	struct hrtimer *timer = __DECONST(struct hrtimer *, const_timer);

	lwkt_gettoken(&timer->timer_token);
	ret = timer->active;
	lwkt_reltoken(&timer->timer_token);
	return ret;
}
