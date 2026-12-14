/*
 * Copyright (c) 2005,2008,2020 The DragonFly Project.
 * Copyright (c) 2026 The DragonFly Project.
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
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
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT
 * OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#ifndef _CPU_TLS_H_
#define _CPU_TLS_H_

#ifndef _SYS_TYPES_H_
#include <sys/types.h>
#endif
#ifndef _SYS_TLS_H_
#include <sys/tls.h>
#endif

/* TPIDR_EL0 points at the two-word ABI header preceding static TLS. */
struct tls_tcb {
	struct tls_tcb *tcb_self;
	void *tcb_pthread;
	int *tcb_errno_p;
	void *tcb_segstack;
	void *tcb_allocation;
	void *tcb_unused;
	void *tcb_dtv;
	void *tcb_reserved;
};

struct tls_dtv {
	uintptr_t dtv_generation;
	uintptr_t dtv_max_index;
	void *dtv_offset[1];
};

#define RTLD_TCB_HAS_SELF_POINTER
#define RTLD_STATIC_TLS_ALIGN		16
#define RTLD_STATIC_TLS_ALIGN_MASK	(RTLD_STATIC_TLS_ALIGN - 1)
#define RTLD_STATIC_TLS_EXTRA_MIN	2048
#define RTLD_STATIC_TLS_EXTRA_MAX	(1ULL * 1024 * 1024 * 1024)
#define RTLD_STATIC_TLS_EXTRA_DEFAULT	6144
#define RTLD_STATIC_TLS_VARIANT_I

/*
 * ARM64 TLS save structure for vkernel support (stub).
 * ARM64 uses TPIDR_EL0 for TLS, no descriptor tables needed.
 */
struct savetls {
	void	*tls_base;	/* TLS base pointer (TPIDR_EL0) */
	long	tls_size;	/* as set by set_tls_area(2) */
};

#ifndef _KERNEL
#define TLS_TP_OFFSET	__builtin_offsetof(struct tls_tcb, tcb_dtv)

static __inline struct tls_tcb *
tls_get_tcb(void)
{
	return (struct tls_tcb *)((char *)__builtin_thread_pointer() -
	    TLS_TP_OFFSET);
}

static __inline void *
tls_get_curthread(void)
{
	return tls_get_tcb()->tcb_pthread;
}

static __inline void
tls_set_tcb(struct tls_tcb *tcb)
{
	__asm __volatile("msr tpidr_el0, %0" : : "r" (&tcb->tcb_dtv) : "memory");
}

struct tls_tcb *_rtld_allocate_tls(void);
struct tls_tcb *_libc_allocate_tls(void);
struct tls_tcb *_libc_init_tls(void);
struct tls_tcb *_init_tls(void);
void _rtld_free_tls(struct tls_tcb *);
void _libc_free_tls(struct tls_tcb *);
void _rtld_call_init(void);
#endif

#endif /* !_CPU_TLS_H_ */
