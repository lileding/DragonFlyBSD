/*
 * Copyright (c) 2010 Isilon Systems, Inc.
 * Copyright (c) 2010 iX Systems, Inc.
 * Copyright (c) 2010 Panasas, Inc.
 * Copyright (c) 2014-2020 François Tigeot <ftigeot@wolfpond.org>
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
#ifndef _LINUX_TIMER_H_
#define _LINUX_TIMER_H_

#include <linux/list.h>
#include <linux/ktime.h>
#include <linux/jiffies.h>
#include <linux/stddef.h>
#include <linux/stringify.h>

#include <sys/callout.h>
#include <sys/lock.h>

/* Imported OpenBSD DRM uses struct timeout for tick-based timers. */
#define timer_list timeout
struct timeout {
	struct callout	timer_callout;
	struct lock	timer_lock;
	bool		draining;
	union {
		void (*function)(unsigned long);
		void (*timer_fn)(struct timeout *);
	};
	unsigned long	data;
	void		(*callout_fn)(void *);
	void		*callout_arg;
	union {
		unsigned long expires;
		unsigned long to_time;
	};
};

static inline void
_timer_fn(void *context)
{
	struct timer_list *timer;

	timer = context;
	timer->function(timer->data);
}

static inline void
drm_linux_timer_fn(void *arg)
{
	struct timeout *timer = arg;

	timer->timer_fn(timer);
}

static inline void
timeout_set(struct timeout *timer, void (*fn)(void *), void *arg)
{
	lockinit(&timer->timer_lock, "drmtimer", 0, 0);
	timer->draining = false;
	timer->callout_fn = fn;
	timer->callout_arg = arg;
	callout_init_mp(&timer->timer_callout);
}

#define	setup_timer(timer, func, dat)					\
do {									\
	(timer)->function = (func);					\
	(timer)->data = (dat);						\
	timeout_set((timer), _timer_fn, (timer));			\
} while (0)

#define setup_timer_on_stack(t, f,d)	setup_timer(t, f, d)

#define __setup_timer(timer, func, data, flags)				\
do {									\
	setup_timer(timer, func, data);					\
} while (0)

#define	init_timer(timer)						\
do {									\
	(timer)->function = NULL;					\
	(timer)->data = 0;						\
	timeout_set((timer), _timer_fn, (timer));			\
} while (0)

int drm_timer_reset(struct timeout *, unsigned long, int);
int drm_timer_delete(struct timeout *, bool, bool);
bool timeout_pending(const struct timeout *);

static inline void
mod_timer(struct timer_list *timer, unsigned long expires)
{
	unsigned long now = jiffies;
	unsigned long delay = time_after(expires, now) ? expires - now : 1;

	drm_timer_reset(timer, expires, delay > INT_MAX ? INT_MAX : delay);
}

#define mod_timer_pinned(timer, exp)	mod_timer(timer, exp)
#define add_timer(timer)		mod_timer((timer), (timer)->expires)

#define del_timer(t)		drm_timer_delete((t), false, false)
#define del_timer_sync(t)	drm_timer_delete((t), true, false)
#define timer_delete(t)		del_timer(t)
#define timer_delete_sync(t)	del_timer_sync(t)
#define timer_shutdown_sync(t)	drm_timer_delete((t), true, true)
#define del_singleshot_timer_sync(t)	del_timer_sync(t)
#define timer_pending(t)	timeout_pending(t)

static inline unsigned long
round_jiffies(unsigned long j)
{
	return roundup(j, hz);
}

static inline unsigned long
round_jiffies_up(unsigned long j)
{
	return roundup(j, hz);
}

static inline unsigned long
round_jiffies_up_relative(unsigned long j)
{
	return roundup(j, hz);
}

#define destroy_timer_on_stack(timer)	timer_shutdown_sync(timer)

#define TIMER_IRQSAFE	0x00200000

#define from_timer(var, arg, field)			\
        container_of(arg, typeof(*(var)), field)

static inline void
timer_setup(struct timer_list *timer,
	    void (*callback)(struct timer_list *),
	    unsigned int flags)
{
	timer->timer_fn = callback;
	timeout_set(timer, drm_linux_timer_fn, timer);
}

static inline int
timeout_add(struct timeout *timer, int to_ticks)
{
	if (to_ticks <= 0)
		to_ticks = 1;
	return drm_timer_reset(timer, jiffies + to_ticks, to_ticks);
}

static inline int
timeout_add_msec(struct timeout *timer, int msecs)
{
	int to_ticks;

	if (msecs <= 0)
		to_ticks = 1;
	else {
		uint64_t t = howmany((uint64_t)msecs * hz, 1000ULL);
		to_ticks = t > INT_MAX ? INT_MAX : (int)t;
	}
	return timeout_add(timer, to_ticks);
}

static inline int
timeout_add_nsec(struct timeout *timer, uint64_t nsecs)
{
	uint64_t msecs = howmany(nsecs, 1000000ULL);

	return timeout_add_msec(timer, msecs > INT_MAX ? INT_MAX : (int)msecs);
}

static inline int
timeout_del(struct timeout *timer)
{
	return drm_timer_delete(timer, false, false);
}

static inline int
timeout_del_barrier(struct timeout *timer)
{
	return drm_timer_delete(timer, true, false);
}

#endif /* _LINUX_TIMER_H_ */
