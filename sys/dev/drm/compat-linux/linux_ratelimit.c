/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

#include <sys/param.h>
#include <sys/kernel.h>
#include <sys/spinlock2.h>
#include <machine/limits.h>
#include <linux/ratelimit.h>
#include <linux/printk.h>

/*
 * Like ppsratecheck(), count admissions in a fixed window.  DRM callers
 * specify the interval in ticks and can share a state with interrupt code.
 */
int
linux_ratelimit(struct ratelimit_state *rs, const char *func)
{
	unsigned long now;
	int allow, missed = 0;

	spin_lock(&rs->lock);
	if (rs->interval == DEFAULT_RATELIMIT_INTERVAL)
		rs->interval = 5 * hz;
	if (rs->interval <= 0 || rs->burst <= 0) {
		allow = rs->interval == 0 || rs->burst > 0;
	} else {
		now = sbticks;
		if (rs->used == 0 || now - rs->begin > (unsigned long)rs->interval) {
			rs->begin = now;
			rs->used = 0;
			if (!(rs->flags & RATELIMIT_MSG_ON_RELEASE)) {
				missed = rs->missed;
				rs->missed = 0;
			}
		}
		allow = rs->used < rs->burst;
		if (allow)
			++rs->used;
	}
	if (!allow && rs->missed < INT_MAX)
		++rs->missed;
	spin_unlock(&rs->lock);

	if (missed)
		kprintf("%s: %d callbacks suppressed\n", func, missed);
	return allow;
}

/* Unlike the per-site logging macros, printk_ratelimit shares one budget. */
int
printk_ratelimit(void)
{
	static DEFINE_RATELIMIT_STATE(rs, DEFAULT_RATELIMIT_INTERVAL,
	    DEFAULT_RATELIMIT_BURST);

	return __ratelimit(&rs);
}
