/*-
 * Copyright (c) 2010 Isilon Systems, Inc.
 * Copyright (c) 2010 iX Systems, Inc.
 * Copyright (c) 2010 Panasas, Inc.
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
#ifndef _ASM_UACCESS_H_
#define _ASM_UACCESS_H_

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/thread2.h>
#include <linux/compiler.h>
#include <vm/vm.h>
#include <vm/pmap.h>
#include <machine/pmap.h>
#include <machine/vmparam.h>

#define get_user(x, ptr) ({						\
	__auto_type __val = (__typeof__(*(ptr)))0;			\
	int __err = copyin((ptr), &__val, sizeof(__val));		\
	(x) = __err ? 0 : __val;					\
	__err ? -EFAULT : 0;						\
})

static inline long
copy_to_user(void *to, const void *from, unsigned long n)
{
	if (copyout(from, to, n) != 0)
		return n;
	return 0;
}

static inline long
copy_from_user(void *to, const void *from, unsigned long n)
{
	if (copyin(from, to, n) != 0)
		return n;
	return 0;
}

static inline int
__copy_to_user(void *to, const void *from, unsigned len)
{
	if (copyout(from, to, len))
		return len;
	return 0;
}

static inline unsigned long
__copy_from_user(void *to, const void *from, unsigned len)
{
	if (copyin(from, to, len))
		return len;
	return 0;
}

/* The native nofault helpers clear TDF_NOFAULT on return.  Preserve
 * an enclosing pagefault_disable() by using its existing protection. */
static inline unsigned long
__copy_from_user_inatomic(void *dst, const void __user *src, unsigned long n)
{
	int error;

	if (curthread->td_flags & TDF_NOFAULT)
		error = copyin(src, dst, n);
	else
		error = copyin_nofault(src, dst, n);
	return error ? n : 0;
}

static inline unsigned long
__copy_to_user_inatomic(void __user *dst, const void *src, unsigned long n)
{
	int error;

	if (curthread->td_flags & TDF_NOFAULT)
		error = copyout(src, dst, n);
	else
		error = copyout_nofault(src, dst, n);
	return error ? n : 0;
}

/* WC mappings do not require a separate non-temporal copy routine. */
#define __copy_from_user_inatomic_nocache __copy_from_user_inatomic

#define __get_user(x, ptr)	get_user((x), (ptr))

#define __put_user(value, uptr)						\
({									\
	__typeof(*(uptr)) __tmpval = (value);				\
	copyout(&__tmpval, (uptr), sizeof(__tmpval)) ? -EFAULT : 0;	\
})

#define put_user(_x, _p)	__put_user(_x, _p)

#define unsafe_put_user(x, ptr, err) do { \
	if (unlikely(__put_user(x, ptr))) \
		goto err; \
} while (0)

/* TODO: check me, taken from FreeBSD */
static inline int
access_ok(const void *uaddr, size_t len)
{
	uintptr_t saddr;
	uintptr_t eaddr;

	/* get start and end address */
	saddr = (uintptr_t)uaddr;
	eaddr = (uintptr_t)uaddr + len;

	/* verify addresses are valid for userspace */
	return ((saddr == eaddr) ||
	    (eaddr > saddr && eaddr <= VM_MAX_USER_ADDRESS));
}

/* copyin/copyout perform each access. The begin operation checks the range. */
#define user_access_begin(addr, size) access_ok((addr), (size))
#define user_access_end() do { } while (0)
#define user_write_access_begin(addr, size) user_access_begin((addr), (size))
#define user_write_access_end() user_access_end()


#define copy_from_user_inatomic_nontemporal	__copy_from_user_inatomic_nocache

#endif	/* _ASM_UACCESS_H_ */
