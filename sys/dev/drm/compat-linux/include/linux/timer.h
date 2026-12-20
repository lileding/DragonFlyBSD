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

/* Imported OpenBSD DRM uses struct timeout for tick-based timers. */
#define timer_list timeout
struct timeout {
	struct callout	timer_callout;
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

#define	mod_timer(timer, exp)						\
do {									\
	(timer)->expires = (exp);					\
	callout_reset(&(timer)->timer_callout, (exp) - jiffies,		\
	    (timer)->callout_fn, (timer)->callout_arg);			\
} while (0)

#define mod_timer_pinned(timer, exp)	mod_timer(timer, exp)

#define	add_timer(timer)						\
	callout_reset(&(timer)->timer_callout,				\
	    (timer)->expires - jiffies, (timer)->callout_fn,		\
	    (timer)->callout_arg)

static inline int
del_timer(struct timer_list *timer)
{
	return callout_stop(&(timer)->timer_callout);
}

static inline int
del_timer_sync(struct timer_list *timer)
{
	return callout_drain(&(timer)->timer_callout) == 0;
}

#define timer_delete(t)	del_timer(t)
#define timer_delete_sync(t)	callout_drain(&(t)->timer_callout)

#define del_singleshot_timer_sync(timer)	del_timer_sync(timer)

#define	timer_pending(timer)	callout_pending(__DECONST(struct callout *, &(timer)->timer_callout))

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

#define destroy_timer_on_stack(timer)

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


#define timer_shutdown_sync(t)	timer_delete_sync(t)


static inline int
timeout_add(struct timeout *timer, int to_ticks)
{
	int was_pending = callout_pending(&timer->timer_callout);

	if (to_ticks <= 0)
		to_ticks = 1;
	timer->to_time = jiffies + to_ticks;
	callout_reset(&timer->timer_callout, to_ticks,
	    timer->callout_fn, timer->callout_arg);
	return !was_pending;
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
	int ret = callout_stop(&timer->timer_callout);

	if (ret)
		timer->to_time = 0;
	return ret;
}

static inline int
timeout_del_barrier(struct timeout *timer)
{
	int ret = callout_drain(&timer->timer_callout);

	timer->to_time = 0;
	return ret;
}

static inline bool
timeout_pending(const struct timeout *timer)
{
	return callout_pending(__DECONST(struct callout *, &timer->timer_callout));
}

#endif /* _LINUX_TIMER_H_ */
