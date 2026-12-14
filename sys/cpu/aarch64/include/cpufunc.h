/*-
 * Copyright (c) 2026 The DragonFly Project.
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE
 * COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF
 * THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#ifndef _CPU_CPUFUNC_H_
#define	_CPU_CPUFUNC_H_

#include <sys/cdefs.h>
#include <sys/types.h>
#include <machine/clock.h>
#ifdef _KERNEL
#include <machine/smp.h>
#include <machine/md_var.h>
#endif

static __inline void
cpu_ccfence(void)
{
	__asm __volatile("" ::: "memory");
}

/*
 * Memory barrier functions for ARM64.
 *
 * ARM64 has a weakly-ordered memory model, so we need real hardware
 * barriers, not just compiler fences.
 *
 * dmb ishst - Data Memory Barrier, Inner Shareable, Store
 *             Ensures all stores before the barrier are visible before
 *             any stores after the barrier.
 *
 * dmb ishld - Data Memory Barrier, Inner Shareable, Load
 *             Ensures all loads before the barrier complete before
 *             any loads after the barrier.
 *
 * dmb ish   - Data Memory Barrier, Inner Shareable
 *             Full barrier for both loads and stores.
 */
static __inline void
cpu_sfence(void)
{
	__asm __volatile("dmb ishst" ::: "memory");
}

static __inline void
cpu_mfence(void)
{
	__asm __volatile("dmb ish" ::: "memory");
}

static __inline void
cpu_lfence(void)
{
	__asm __volatile("dmb ishld" ::: "memory");
}

static __inline void
cpu_enable_intr(void)
{
	/* Clear IRQ and FIQ mask bits in DAIF */
	__asm __volatile("msr daifclr, #3" ::: "memory");
}

static __inline void
cpu_disable_intr(void)
{
	/* Set IRQ and FIQ mask bits in DAIF */
	__asm __volatile("msr daifset, #3" ::: "memory");
}

/*
 * Mask IRQ and FIQ, returning the previous DAIF value for intr_restore().
 */
static __inline register_t
intr_disable(void)
{
	register_t daif;

	__asm __volatile(
	    "mrs %0, daif\n"
	    "msr daifset, #3"	/* DAIF_I | DAIF_F */
	    : "=&r" (daif) : : "memory");
	return (daif);
}

static __inline void
intr_restore(register_t daif)
{
	__asm __volatile("msr daif, %0" : : "r" (daif) : "memory");
}

static __inline void
cpu_halt(void)
{
	__asm __volatile("wfi" ::: "memory");
}

static __inline void
cpu_pause(void)
{
	__asm __volatile("" ::: "memory");
}

static __inline tsc_uclock_t
rdtsc(void)
{
	u_int64_t value;

	__asm __volatile("mrs %0, cntvct_el0" : "=r" (value));
	return (value);
}

static __inline tsc_uclock_t
rdtsc_ordered(void)
{
	return (rdtsc());
}

static __inline u_long
read_rflags(void)
{
	return (0);
}

static __inline void
write_rflags(u_long rf __unused)
{
}

static __inline u_int
bsfl(u_int mask)
{
	return (__builtin_ctz(mask));
}

static __inline u_int
bsrl(u_int mask)
{
	return (31 - __builtin_clz(mask));
}

static __inline u_long
bsrq(u_long mask)
{
	return (63 - __builtin_clzl(mask));
}

/*
 * TLB invalidation routines for arm64.
 */
static __inline void
cpu_invltlb(void)
{
	__asm __volatile(
	    "dsb	ishst\n"
	    "tlbi	vmalle1\n"
	    "dsb	ish\n"
	    "isb"
	    ::: "memory"
	);
}

static __inline void
cpu_invlpg(void *va)
{
	uint64_t r = (uint64_t)va >> 12;

	__asm __volatile(
	    "dsb	ishst\n"
	    "tlbi	vaae1is, %0\n"
	    "dsb	ish\n"
	    "isb"
	    :: "r"(r) : "memory"
	);
}

#define	readw(va)	(*(volatile uint16_t *)(va))
#define	writeb(va, d)	(*(volatile uint8_t *)(va) = (d))
#define	writew(va, d)	(*(volatile uint16_t *)(va) = (d))
#define	writel(va, d)	(*(volatile uint32_t *)(va) = (d))

#endif /* _CPU_CPUFUNC_H_ */
