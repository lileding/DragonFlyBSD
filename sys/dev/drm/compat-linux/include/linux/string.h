/*
 * Copyright (c) 2010 Isilon Systems, Inc.
 * Copyright (c) 2010 iX Systems, Inc.
 * Copyright (c) 2010 Panasas, Inc.
 * Copyright (c) 2013, 2014 Mellanox Technologies, Ltd.
 * Copyright (c) 2018 François Tigeot <ftigeot@wolfpond.org>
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

#ifndef	_LINUX_STRING_H_
#define	_LINUX_STRING_H_

#include <linux/compiler.h>
#include <linux/types.h>
#include <linux/stddef.h>
#include <sys/stdarg.h>
#include <sys/errno.h>
#include <sys/malloc.h>
#include <sys/systm.h>

static inline int
match_string(const char *const *array, size_t count, const char *str)
{
	for (size_t i = 0; i < count && array[i] != NULL; ++i) {
		if (strcmp(array[i], str) == 0)
			return i;
	}
	return -EINVAL;
}

static inline ssize_t
strscpy(char *dst, const char *src, size_t size)
{
	size_t n;

	if (!size)
		return -E2BIG;
	for (n = 0; n + 1 < size && src[n]; n++)
		dst[n] = src[n];
	if (src[n]) {
		dst[n] = '\0';
		return -E2BIG;
	}
	dst[n] = '\0';
	return (ssize_t)n;
}

static inline ssize_t
strscpy_pad(char *dst, const char *src, size_t size)
{
	ssize_t n = strscpy(dst, src, size);

	if (n >= 0)
		memset(dst + n, 0, size - n);
	return n;
}

#define __UNCONST(a)	((void *)(unsigned long)(const void *)(a))

static inline void *
memchr_inv(const void *buffer, int c, size_t len)
{
	const uint8_t byte = c;	/* XXX lose */
	const char *p;

	for (p = buffer; len-- > 0; p++)
		if (*p != byte)
			return __UNCONST(p);

	return NULL;
}

static inline bool
mem_is_zero(const void *buf, size_t len)
{
	return memchr_inv(buf, 0, len) == NULL;
}

void *kmemdup(const void *src, size_t len, gfp_t gfp);

/* The kernel's kstrdup takes a malloc type and always uses M_WAITOK. */
static inline char *
linux_kstrdup(const char *src, gfp_t flags)
{
	if (src == NULL)
		return NULL;
	return kmemdup(src, strlen(src) + 1, flags);
}

#undef kstrdup
#define kstrdup linux_kstrdup

static inline void *
kmemdup_array(const void *src, size_t count, size_t size, gfp_t flags)
{
	if (size && count > SIZE_MAX / size)
		return NULL;
	return kmemdup(src, count * size, flags);
}

#include <asm/string_64.h>	/* for memset64() */


void *memdup_user(const void __user *src, size_t len);
void *memdup_array_user(const void __user *src, size_t n, size_t size);
#define vmemdup_array_user memdup_array_user

#endif	/* _LINUX_STRING_H_ */
