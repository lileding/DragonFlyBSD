/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

/* DragonFly callouts shared by the Linux and OpenBSD DRM timer APIs. */
#include <linux/timer.h>

int
drm_timer_reset(struct timeout *timer, unsigned long expires, int delay)
{
	int added = 0;

	/* The first callout_reset() can sleep allocating the callout. */
	lockmgr(&timer->timer_lock, LK_EXCLUSIVE);
	if (timer->callout_fn && !timer->draining) {
		added = !callout_pending(&timer->timer_callout);
		timer->expires = expires;
		callout_reset(&timer->timer_callout, delay,
		    timer->callout_fn, timer->callout_arg);
	}
	lockmgr(&timer->timer_lock, LK_RELEASE);
	return added;
}

bool
timeout_pending(const struct timeout *arg)
{
	struct timeout *timer = __DECONST(struct timeout *, arg);
	bool pending;

	lockmgr(&timer->timer_lock, LK_EXCLUSIVE);
	pending = timer->callout_fn && !timer->draining &&
	    callout_pending(&timer->timer_callout);
	lockmgr(&timer->timer_lock, LK_RELEASE);
	return pending;
}

/*
 * A native stop may return zero even when it dequeued a pending callout.
 * Serialize the pending check and stop against other deleters.  Never hold
 * the lock across a drain: the running callback may try to rearm.
 */
int
drm_timer_delete(struct timeout *timer, bool sync, bool shutdown)
{
	int pending;

	lockmgr(&timer->timer_lock, LK_EXCLUSIVE);
	while (sync && timer->draining)
		lksleep(timer, &timer->timer_lock, 0, "drmdel", 0);
	if (timer->draining || !timer->callout_fn) {
		lockmgr(&timer->timer_lock, LK_RELEASE);
		return 0;
	}
	pending = callout_pending(&timer->timer_callout);
	timer->draining = sync;
	if (sync || pending)
		timer->to_time = 0;
	if (shutdown)
		timer->callout_fn = NULL;
	if (!sync)
		callout_stop_async(&timer->timer_callout);
	lockmgr(&timer->timer_lock, LK_RELEASE);

	if (sync) {
		if (shutdown)
			callout_terminate(&timer->timer_callout);
		else
			pending |= callout_drain(&timer->timer_callout);
		lockmgr(&timer->timer_lock, LK_EXCLUSIVE);
		timer->draining = false;
		wakeup(timer);
		lockmgr(&timer->timer_lock, LK_RELEASE);
	}
	return pending;
}
