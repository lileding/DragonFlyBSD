/*
 * Copyright (c) 2015-2020 François Tigeot <ftigeot@wolfpond.org>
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

#ifndef _LINUX_SPINLOCK_H_
#define _LINUX_SPINLOCK_H_

#include <linux/typecheck.h>
#include <linux/preempt.h>
#include <linux/linkage.h>
#include <linux/compiler.h>
#include <linux/irqflags.h>
#include <linux/thread_info.h>
#include <linux/kernel.h>
#include <linux/stringify.h>
#include <linux/bottom_half.h>
#include <asm/barrier.h>

#include <linux/spinlock_types.h>

#include <linux/rwlock.h>

#include <sys/spinlock2.h>
#include <sys/lock.h>

/* Keep native interrupt spins distinct from the lockmgr-backed DRM locks. */
static inline void
drm_spin_lock(spinlock_t *lock, const char *ident __unused)
{
	lockmgr(lock, LK_EXCLUSIVE);
}

static inline void
drm_spin_unlock(spinlock_t *lock)
{
	lockmgr(lock, LK_RELEASE);
}

#undef spin_lock
#define spin_lock(l)	_Generic((l), struct spinlock *: _spin_lock,	\
			    spinlock_t *: drm_spin_lock)((l), __func__)
#define spin_unlock(l)	_Generic((l), struct spinlock *: spin_unlock,	\
			    spinlock_t *: drm_spin_unlock)(l)

static inline int
drm_spin_trylock(spinlock_t *lock)
{
	return lockmgr_try(lock, LK_EXCLUSIVE);
}

#define spin_trylock(l) _Generic((l), struct spinlock *: spin_trylock, \
			    spinlock_t *: drm_spin_trylock)(l)

#include <sys/mutex2.h>

enum { IPL_NONE, IPL_TTY };

static inline void
drm_lock_init_ipl(struct lock *lock, int ipl __unused)
{
#ifdef KBUILD_MODNAME
	lockinit(lock, KBUILD_MODNAME, 0, 0);
#else
	lockinit(lock, "drm", 0, 0);
#endif
}

static inline void
drm_mutex_init_ipl(struct mutex *mtx, int ipl)
{
	drm_lock_init_ipl(&mtx->native, ipl);
}

static inline void
drm_spin_init_ipl(spinlock_t *lock, int ipl)
{
#ifdef DRM_RECURSIVE_SPIN
	if (ipl == IPL_NONE) {
		lockinit(lock, __XSTRING(DRM_RECURSIVE_SPIN), 0, LK_CANRECURSE);
		return;
	}
#endif
	drm_lock_init_ipl(lock, ipl);
}

/* The port runs DRM interrupt work in threads. Its imported mutexes
 * retain their lockmgr backend for both IPL_NONE and IPL_TTY. */
#define mtx_init(l, v) _Generic((l), mtx_t *: mtx_init,			\
			    spinlock_t *: drm_spin_init_ipl,			\
			    struct mutex *: drm_mutex_init_ipl)((l), (v))

/* Subclasses are lockdep annotations; the lock operation is identical. */
#define spin_lock_nested(l, subclass)	spin_lock(l)

#define spin_is_locked(l) _Generic((l), struct spinlock *: spin_held, \
			    spinlock_t *: lockinuse)(l)

#define assert_spin_locked(x)	KKASSERT(lockinuse(x))

/*
 * The spin_lock_irq() family of functions stop hardware interrupts
 * from being delivered to the local CPU.
 */
static inline void spin_lock_irq(spinlock_t *lock)
{
	local_irq_disable();
	lockmgr(lock, LK_EXCLUSIVE);
}

static inline int spin_trylock_irq(spinlock_t *lock)
{
	local_irq_disable();
	if (drm_spin_trylock(lock))
		return 1;
	local_irq_enable();
	return 0;
}

static inline void spin_unlock_irq(spinlock_t *lock)
{
	lockmgr(lock, LK_RELEASE);
	local_irq_enable();
}

#define spin_trylock_irqsave(lock, flags) ({		\
	bool __locked;					\
	local_irq_save(flags);				\
	__locked = drm_spin_trylock(lock);	\
	if (!__locked)					\
		local_irq_restore(flags);		\
	__locked;					\
})

#define spin_lock_irqsave(lock, flags)  \
({                                      \
        local_irq_save(flags);          \
        lockmgr(lock, LK_EXCLUSIVE);    \
})

#define atomic_dec_and_lock_irqsave(v, lock, flags) ({ \
	bool __last = false; \
	if (!atomic_add_unless((v), -1, 1)) { \
		spin_lock_irqsave((lock), (flags)); \
		__last = atomic_dec_and_test(v); \
		if (!__last) \
			spin_unlock_irqrestore((lock), (flags)); \
	} \
	__last; \
})

static inline void
spin_unlock_irqrestore(spinlock_t *lock, unsigned long flags)
{
	lockmgr(lock, LK_RELEASE);
	local_irq_restore(flags);
}

/*
  XXX: the spin_lock_bh() and spin_unlock_bh() functions are possibly incorrect
  XXX: see also in_interrupt()
*/
static inline void
spin_lock_bh(struct lock *lock)
{
	crit_enter();
	lockmgr(lock, LK_EXCLUSIVE);
}

static inline void
spin_unlock_bh(struct lock *lock)
{
	lockmgr(lock, LK_RELEASE);
	crit_exit();
}

#define DEFINE_SPINLOCK(x)	struct lock x = LOCK_INITIALIZER("ds##x", 0, 0)

#define spin_lock_irqsave_nested(lock, flags, subclass)	\
	    spin_lock_irqsave(lock, flags)


#ifndef MTX_NOWITNESS
#define MTX_NOWITNESS	0
#endif
#define mtx_init_flags(l, ipl, name, flags)	mtx_init((l), (ipl))

#endif	/* _LINUX_SPINLOCK_H_ */
