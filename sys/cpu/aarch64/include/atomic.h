/*-
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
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
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF
 * THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#ifndef _CPU_ATOMIC_H_
#define _CPU_ATOMIC_H_

#include <sys/types.h>
#include <sys/atomic_common.h>

#define ATOMIC_LOAD_ACQ(type, p) __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define ATOMIC_STORE_REL(type, p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)

static __inline void
atomic_set_int(volatile u_int *p, u_int v)
{
	__atomic_fetch_or(p, v, __ATOMIC_SEQ_CST);
}

static __inline void
atomic_clear_int(volatile u_int *p, u_int v)
{
	__atomic_fetch_and(p, ~v, __ATOMIC_SEQ_CST);
}

static __inline void
atomic_add_int(volatile u_int *p, u_int v)
{
	__atomic_fetch_add(p, v, __ATOMIC_SEQ_CST);
}

static __inline void
atomic_subtract_int(volatile u_int *p, u_int v)
{
	__atomic_fetch_sub(p, v, __ATOMIC_SEQ_CST);
}

/*
 * Interrupt interlock, the basis of LWKT serializers.  The same 32 bit
 * word as on x86_64:
 *
 *	bit 0-29	interrupt handler wait counter
 *	bit 30		interrupt handler disabled bit
 *	bit 31		interrupt handler currently running bit (1 = run)
 *
 * atomic_intr_cond_try() sets bit 31, returning 0 on success and 1 if it
 * was already set; atomic_intr_cond_enter() calls func(arg) until it gets
 * it, counting itself as a waiter meanwhile; atomic_intr_cond_exit()
 * clears it and calls func(arg) once if there are waiters.  See the
 * x86_64 <machine/atomic.h> for the full description.
 */
#define	ATOMIC_INTR_RUN		0x80000000U
#define	ATOMIC_INTR_DISABLED	0x40000000U
#define	ATOMIC_INTR_WAITMASK	0x3FFFFFFFU

static __inline void
atomic_intr_init(__atomic_intr_t *p)
{
	*p = 0;
}

static __inline int
atomic_intr_handler_disable(__atomic_intr_t *p)
{
	u_int v;

	v = __atomic_fetch_or((volatile u_int *)p, ATOMIC_INTR_DISABLED,
	    __ATOMIC_SEQ_CST);
	return ((v & ATOMIC_INTR_RUN) != 0);
}

static __inline void
atomic_intr_handler_enable(__atomic_intr_t *p)
{
	__atomic_fetch_and((volatile u_int *)p, ~ATOMIC_INTR_DISABLED,
	    __ATOMIC_SEQ_CST);
}

static __inline int
atomic_intr_handler_is_enabled(__atomic_intr_t *p)
{
	return ((*(volatile u_int *)p & ATOMIC_INTR_DISABLED) != 0);
}

static __inline void
atomic_intr_cond_inc(__atomic_intr_t *p)
{
	__atomic_fetch_add((volatile u_int *)p, 1, __ATOMIC_SEQ_CST);
}

static __inline void
atomic_intr_cond_dec(__atomic_intr_t *p)
{
	__atomic_fetch_sub((volatile u_int *)p, 1, __ATOMIC_SEQ_CST);
}

static __inline int
atomic_intr_cond_try(__atomic_intr_t *p)
{
	u_int v;

	v = __atomic_fetch_or((volatile u_int *)p, ATOMIC_INTR_RUN,
	    __ATOMIC_SEQ_CST);
	return ((v & ATOMIC_INTR_RUN) ? 1 : 0);
}

static __inline void
atomic_intr_cond_enter(__atomic_intr_t *p, void (*func)(void *), void *arg)
{
	if (atomic_intr_cond_try(p) == 0)
		return;
	atomic_intr_cond_inc(p);
	while (atomic_intr_cond_try(p) != 0)
		func(arg);
	atomic_intr_cond_dec(p);
}

static __inline int
atomic_intr_cond_test(__atomic_intr_t *p)
{
	return ((*(volatile u_int *)p & ATOMIC_INTR_RUN) != 0);
}

static __inline void
atomic_intr_cond_exit(__atomic_intr_t *p, void (*func)(void *), void *arg)
{
	u_int v;

	v = __atomic_fetch_and((volatile u_int *)p, ~ATOMIC_INTR_RUN,
	    __ATOMIC_SEQ_CST);
	if (v & ATOMIC_INTR_WAITMASK)
		func(arg);
}

static __inline void
atomic_set_short(volatile u_short *p, u_short v)
{
	__atomic_fetch_or(p, v, __ATOMIC_SEQ_CST);
}

static __inline void
atomic_clear_short(volatile u_short *p, u_short v)
{
	__atomic_fetch_and(p, (u_short)~v, __ATOMIC_SEQ_CST);
}

static __inline void
atomic_add_char(volatile u_char *p, u_char v)
{
	__atomic_fetch_add(p, v, __ATOMIC_SEQ_CST);
}

static __inline void
atomic_set_char(volatile u_char *p, u_char v)
{
	__atomic_fetch_or(p, v, __ATOMIC_SEQ_CST);
}

static __inline void
atomic_clear_char(volatile u_char *p, u_char v)
{
	__atomic_fetch_and(p, (u_char)~v, __ATOMIC_SEQ_CST);
}

static __inline void
atomic_set_long(volatile u_long *p, u_long v)
{
	__atomic_fetch_or(p, v, __ATOMIC_SEQ_CST);
}

static __inline void
atomic_clear_long(volatile u_long *p, u_long v)
{
	__atomic_fetch_and(p, ~v, __ATOMIC_SEQ_CST);
}

static __inline void
atomic_add_long(volatile u_long *p, u_long v)
{
	__atomic_fetch_add(p, v, __ATOMIC_SEQ_CST);
}

static __inline void
atomic_subtract_long(volatile u_long *p, u_long v)
{
	__atomic_fetch_sub(p, v, __ATOMIC_SEQ_CST);
}

#define	atomic_set_acq_int		atomic_set_int
#define	atomic_set_rel_int		atomic_set_int
#define	atomic_clear_acq_int		atomic_clear_int
#define	atomic_clear_rel_int		atomic_clear_int
#define	atomic_add_acq_int		atomic_add_int
#define	atomic_add_rel_int		atomic_add_int
#define	atomic_subtract_acq_int		atomic_subtract_int
#define	atomic_subtract_rel_int		atomic_subtract_int

#define	atomic_set_acq_long		atomic_set_long
#define	atomic_set_rel_long		atomic_set_long
#define	atomic_clear_acq_long		atomic_clear_long
#define	atomic_clear_rel_long		atomic_clear_long
#define	atomic_add_acq_long		atomic_add_long
#define	atomic_add_rel_long		atomic_add_long
#define	atomic_subtract_acq_long	atomic_subtract_long
#define	atomic_subtract_rel_long	atomic_subtract_long

#define	atomic_load_acq_64		atomic_load_acq_long
#define	atomic_store_rel_64		atomic_store_rel_long
#define	atomic_swap_64			atomic_swap_long
#define	atomic_fetchadd_64		atomic_fetchadd_long
#define	atomic_add_64			atomic_add_long
#define	atomic_subtract_64		atomic_subtract_long
#define	atomic_cmpset_64		atomic_cmpset_long
#define	atomic_fcmpset_64		atomic_fcmpset_long
#define	atomic_set_64			atomic_set_long
#define	atomic_clear_64			atomic_clear_long

static __inline u_int
atomic_readandclear_int(volatile u_int *p)
{
	return (__atomic_exchange_n(p, 0, __ATOMIC_SEQ_CST));
}

static __inline u_int
atomic_load_acq_int(volatile u_int *p)
{
	return (__atomic_load_n(p, __ATOMIC_ACQUIRE));
}

static __inline u_long
atomic_readandclear_long(volatile u_long *p)
{
	return (__atomic_exchange_n(p, 0, __ATOMIC_SEQ_CST));
}

static __inline int
atomic_swap_int(volatile int *p, int v)
{
	return (__atomic_exchange_n(p, v, __ATOMIC_SEQ_CST));
}

static __inline long
atomic_swap_long(volatile long *p, long v)
{
	return (__atomic_exchange_n(p, v, __ATOMIC_SEQ_CST));
}

static __inline u_int
atomic_fetchadd_int(volatile u_int *p, u_int v)
{
	return (__atomic_fetch_add(p, v, __ATOMIC_SEQ_CST));
}

static __inline u_long
atomic_fetchadd_long(volatile u_long *p, u_long v)
{
	return (__atomic_fetch_add(p, v, __ATOMIC_SEQ_CST));
}

static __inline int
atomic_cmpset_int(volatile u_int *p, u_int cmpv, u_int newv)
{
	return (__atomic_compare_exchange_n(p, &cmpv, newv, 0,
	    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
}

static __inline int
atomic_fcmpset_int(volatile u_int *p, u_int *cmpv, u_int newv)
{
	return (__atomic_compare_exchange_n(p, cmpv, newv, 0,
	    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
}

static __inline int
atomic_cmpset_long(volatile u_long *p, u_long cmpv, u_long newv)
{
	return (__atomic_compare_exchange_n(p, &cmpv, newv, 0,
	    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
}

static __inline int
atomic_fcmpset_long(volatile u_long *p, u_long *cmpv, u_long newv)
{
	return (__atomic_compare_exchange_n(p, cmpv, newv, 0,
	    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
}

#define atomic_cmpset_ptr(dst, old, new) \
	atomic_cmpset_long((volatile u_long *)(dst), (u_long)(old), \
	    (u_long)(new))

#define atomic_fcmpset_ptr(dst, old, new) \
	atomic_fcmpset_long((volatile u_long *)(dst), (u_long *)(old), \
	    (u_long)(new))

static __inline void *
atomic_swap_ptr(volatile void **addr, void *value)
{
	return ((void *)(uintptr_t)__atomic_exchange_n(
	    (volatile uintptr_t *)addr, (uintptr_t)value,
	    __ATOMIC_SEQ_CST));
}

static __inline void
atomic_add_int_nonlocked(volatile u_int *p, u_int v)
{
	__atomic_fetch_add(p, v, __ATOMIC_RELAXED);
}

static __inline u_long
atomic_load_acq_long(volatile u_long *p)
{
	return (__atomic_load_n(p, __ATOMIC_ACQUIRE));
}

static __inline void
atomic_store_rel_int(volatile u_int *p, u_int v)
{
	__atomic_store_n(p, v, __ATOMIC_RELEASE);
}

static __inline void
atomic_store_rel_long(volatile u_long *p, u_long v)
{
	__atomic_store_n(p, v, __ATOMIC_RELEASE);
}

/*
 * Acquire/release, pointer and fixed size variants of the operations
 * above.  Those are sequentially consistent, so the acquire and release
 * ones can be aliases, as on x86_64.
 */
#define	atomic_cmpset_acq_int		atomic_cmpset_int
#define	atomic_cmpset_rel_int		atomic_cmpset_int
#define	atomic_fcmpset_acq_int		atomic_fcmpset_int
#define	atomic_fcmpset_rel_int		atomic_fcmpset_int
#define	atomic_cmpset_acq_long		atomic_cmpset_long
#define	atomic_cmpset_rel_long		atomic_cmpset_long
#define	atomic_fcmpset_acq_long		atomic_fcmpset_long
#define	atomic_fcmpset_rel_long		atomic_fcmpset_long
#define	atomic_cmpset_acq_ptr		atomic_cmpset_ptr
#define	atomic_cmpset_rel_ptr		atomic_cmpset_ptr

#define	atomic_set_ptr(p, v)		\
	atomic_set_long((volatile u_long *)(p), (u_long)(v))
#define	atomic_clear_ptr(p, v)		\
	atomic_clear_long((volatile u_long *)(p), (u_long)(v))
#define	atomic_add_ptr(p, v)		\
	atomic_add_long((volatile u_long *)(p), (u_long)(v))
#define	atomic_subtract_ptr(p, v)	\
	atomic_subtract_long((volatile u_long *)(p), (u_long)(v))
#define	atomic_load_acq_ptr(p)		\
	atomic_load_acq_long((volatile u_long *)(p))
#define	atomic_store_rel_ptr(p, v)	\
	atomic_store_rel_long((volatile u_long *)(p), (u_long)(v))
#define	atomic_set_acq_ptr		atomic_set_ptr
#define	atomic_set_rel_ptr		atomic_set_ptr
#define	atomic_clear_acq_ptr		atomic_clear_ptr
#define	atomic_clear_rel_ptr		atomic_clear_ptr
#define	atomic_readandclear_ptr(p)	\
	atomic_readandclear_long((volatile u_long *)(p))

#define	atomic_set_32			atomic_set_int
#define	atomic_clear_32			atomic_clear_int
#define	atomic_add_32			atomic_add_int
#define	atomic_subtract_32		atomic_subtract_int
#define	atomic_cmpset_32		atomic_cmpset_int
#define	atomic_fcmpset_32		atomic_fcmpset_int
#define	atomic_fetchadd_32		atomic_fetchadd_int
#define	atomic_readandclear_32		atomic_readandclear_int
#define	atomic_load_acq_32		atomic_load_acq_int
#define	atomic_store_rel_32		atomic_store_rel_int
#define	atomic_cmpset_acq_32		atomic_cmpset_acq_int
#define	atomic_cmpset_rel_32		atomic_cmpset_rel_int
#define	atomic_set_acq_32		atomic_set_acq_int
#define	atomic_set_rel_32		atomic_set_rel_int
#define	atomic_clear_acq_32		atomic_clear_acq_int
#define	atomic_clear_rel_32		atomic_clear_rel_int
#define	atomic_add_acq_32		atomic_add_acq_int
#define	atomic_add_rel_32		atomic_add_rel_int
#define	atomic_subtract_acq_32		atomic_subtract_acq_int
#define	atomic_subtract_rel_32		atomic_subtract_rel_int

#endif /* !_CPU_ATOMIC_H_ */
