/*
 * Copyright (c) 2014 François Tigeot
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

#ifndef _LINUX_DELAY_H_
#define _LINUX_DELAY_H_

#include <linux/jiffies.h>
#include <sys/systm.h>

static inline void msleep(unsigned int msecs)
{
	static int dummy;
	int delay = MAX(msecs*hz/1000, 1);

	tsleep(&dummy, 0, "linux_msleep", delay);
}

/* The imported DRM helpers use this spelling for a sleeping delay. */
#define drm_msleep(ms) msleep(ms)

static inline unsigned long
msleep_interruptible(unsigned int msecs)
{
	static int ident;
	unsigned long start = jiffies;
	int delay = MAX(msecs_to_jiffies(msecs), 1);
	int error;

	error = tsleep(&ident, PCATCH, "lnxms", delay);
	if (error == EINTR || error == ERESTART) {
		unsigned long elapsed = jiffies - start;
		if (elapsed < delay)
			return jiffies_to_msecs(delay - elapsed);
	}
	return 0;
}

static __inline void
mdelay(unsigned long msecs)
{
	int loops = msecs;
	while (loops--)
		DELAY(1000);
}

static inline void ndelay(unsigned long x)
{
	DELAY(howmany(x, 1000));
}

static __inline void
usleep_range(unsigned long min, unsigned long max)
{
	DELAY(min);
}

static inline void
fsleep(unsigned long usecs)
{
	DELAY(usecs);
}

#endif	/* _LINUX_DELAY_H_ */
