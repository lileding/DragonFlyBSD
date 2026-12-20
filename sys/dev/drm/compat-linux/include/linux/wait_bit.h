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

#ifndef _LINUX_WAIT_BIT_H_
#define _LINUX_WAIT_BIT_H_

#include <linux/wait.h>

/* As in OpenBSD, waiters sharing this queue recheck their own condition. */
extern wait_queue_head_t linux_var_waitq;

#define __var_waitqueue(var)	(&linux_var_waitq)
#define wake_up_var(var)	wake_up_all(__var_waitqueue(var))
#define wait_var_event_killable(var, cond) \
	wait_event_killable(linux_var_waitq, (cond))
#define ___wait_var_event(var, cond, state, ex, ret, fn)		\
({									\
	long __ret = (ret);						\
	if ((state) & TASK_INTERRUPTIBLE)				\
		__ret = wait_event_interruptible(linux_var_waitq, (cond)); \
	else								\
		wait_event(linux_var_waitq, (cond));			\
	__ret;								\
})

int wait_on_bit_timeout(unsigned long *word, int bit,
			unsigned mode, unsigned long timeout);

int wait_on_bit(unsigned long *word, int bit, unsigned mode);

#endif	/* _LINUX_WAIT_BIT_H_ */
