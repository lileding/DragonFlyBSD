/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

#ifndef _DRM_OPENBSD_SYS_SYSTM_H_
#define _DRM_OPENBSD_SYS_SYSTM_H_

#include_next <sys/systm.h>

#ifdef DRM_ALLOW_EMPTY_COPY
/*
 * The first copy can have a NULL source and zero bytes. Avoid invoking
 * the builtin then, or GCC can discard the NULL test in the next kfree.
 */
static inline void *
drm_memcpy(void *dst, const void *src, size_t len)
{
	return len ? memcpy(dst, src, len) : dst;
}
#undef memcpy
#define memcpy(dst, src, len) \
	drm_memcpy(__DEQUALIFY(void *, (dst)), \
	    __DEQUALIFY(const void *, (src)), (len))
#endif

/* Accept both OpenBSD 1-argument KASSERT(exp) and DragonFly KASSERT(exp, msg). */
#ifdef INVARIANTS
#define __drm_kassert_1(exp)		KKASSERT(exp)
#define __drm_kassert_2(exp, msg)	do { if (__predict_false(!(exp))) panic msg; } while (0)
#else
#define __drm_kassert_1(exp)		do { } while (0)
#define __drm_kassert_2(exp, msg)	do { } while (0)
#endif
#define __drm_kassert_select(_1, _2, fn, ...) fn
#undef KASSERT
#define KASSERT(...)	\
	__drm_kassert_select(__VA_ARGS__, __drm_kassert_2, __drm_kassert_1)(__VA_ARGS__)

#endif
