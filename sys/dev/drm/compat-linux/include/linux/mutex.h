/*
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

#ifndef _LINUX_MUTEX_H_
#define _LINUX_MUTEX_H_

#include <asm/current.h>
#include <linux/list.h>
#include <linux/lockdep.h>
#include <linux/atomic.h>
#include <linux/printk.h>
#include <asm/processor.h>

#include <sys/drm_mutex.h>

#define mutex_is_locked(lock)	lockinuse(drm_lock_ptr(lock))

#define mutex_lock(lock)	lockmgr(drm_lock_ptr(lock), LK_EXCLUSIVE)
#define mutex_unlock(lock)	lockmgr(drm_lock_ptr(lock), LK_RELEASE)

#include <linux/cleanup.h>

LINUX_DEFINE_CLASS(mutex, struct lock *, mutex_unlock(_T),
    (mutex_lock(l), l), struct lock *l)

#define mutex_trylock(lock)	lockmgr_try(drm_lock_ptr(lock), LK_EXCLUSIVE)

static inline int
mutex_lock_interruptible(struct lock *lock)
{
	int error;

	error = lockmgr(lock, LK_EXCLUSIVE|LK_PCATCH);
	if (error == EINTR || error == ERESTART)
		return -EINTR;
	if (error) {
		pr_warning("mutex_lock_interruptible: lockmgr() error %d\n",
		    error);
		return -error;
	}

	return 0;
}

#define DEFINE_MUTEX(mutex)	\
	struct lock mutex;	\
	LOCK_SYSINIT(mutex, &mutex, "lmutex", LK_CANRECURSE)

static inline void
mutex_destroy(struct lock *mutex)
{
	lockuninit(mutex);
}

#define mutex_destroy(l) mutex_destroy(drm_lock_ptr(l))

#define mutex_lock_interruptible_nested(lock, subclass) \
	mutex_lock_interruptible(lock)

#define mutex_lock_nest_lock(lock, nest) mutex_lock(lock)
#define mutex_lock_nested(lock, unused)	mutex_lock(lock)

enum mutex_trylock_recursive_enum {
	MUTEX_TRYLOCK_FAILED    = 0,
	MUTEX_TRYLOCK_SUCCESS   = 1,
	MUTEX_TRYLOCK_RECURSIVE,
};

static inline enum mutex_trylock_recursive_enum
mutex_trylock_recursive(struct lock *lock)
{
	if (lockowned(lock))
		return MUTEX_TRYLOCK_RECURSIVE;

	if (mutex_trylock(lock))
		return MUTEX_TRYLOCK_SUCCESS;

	return MUTEX_TRYLOCK_FAILED;
}

#endif	/* _LINUX_MUTEX_H_ */
