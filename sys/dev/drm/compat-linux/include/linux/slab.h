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

#ifndef _LINUX_SLAB_H_
#define _LINUX_SLAB_H_

#include <linux/gfp.h>
#include <linux/rcutree.h>
#include <linux/types.h>
#include <linux/overflow.h>

MALLOC_DECLARE(M_DRM);

/* Imported callers omit the malloc type. Keep the native allocation flags. */
#define linux_kmalloc(size, flags)	__kmalloc((size), M_DRM, (flags))
#define __drm_kmalloc_select(_1, _2, _3, fn, ...)	fn
#undef kmalloc
#define kmalloc(...)	\
	__drm_kmalloc_select(__VA_ARGS__, __kmalloc, linux_kmalloc)(__VA_ARGS__)

static inline void *
__drm_krealloc_native(void *p, unsigned long sz, struct malloc_type *t, int f)
{
	return krealloc(p, sz, t, f);
}
#define linux_krealloc(p, sz, f)	__drm_krealloc_native((p), (sz), M_DRM, (f))
#define __drm_krealloc_select(_1, _2, _3, _4, fn, ...)	fn
#undef krealloc
#define krealloc(...)	\
	__drm_krealloc_select(__VA_ARGS__, __drm_krealloc_native, linux_krealloc)(__VA_ARGS__)

static inline void *
krealloc_array(void *p, size_t new_n, size_t new_size, gfp_t flags)
{
	size_t bytes;

	if (check_mul_overflow(new_n, new_size, &bytes))
		return NULL;
	return linux_krealloc(p, bytes, flags);
}

static inline unsigned long
__get_free_page(gfp_t flags)
{
	return (unsigned long)kmalloc(PAGE_SIZE, M_DRM, flags | M_NULLOK);
}

#define ARCH_KMALLOC_MINALIGN __alignof__(long long)
#define ZERO_SIZE_PTR ((void *)16)
#define kzalloc(size, flags)	kmalloc(size, M_DRM, flags | M_ZERO)
#define kvzalloc(size, flags)	kmalloc(size, M_DRM, (flags) | M_ZERO)

#undef kfree
static inline void
drm_kfree(const volatile void *ptr, struct malloc_type *type)
{
	if (ptr != NULL && ptr != ZERO_SIZE_PTR)
		_kfree(__DEQUALIFY(void *, ptr), type);
}
#define kfree(ptr)	drm_kfree((ptr), M_DRM)

static inline void
free_page(unsigned long addr)
{
	kfree((void *)addr);
}

static inline void *
kmalloc_array(size_t n, size_t size, gfp_t flags)
{
	size_t bytes;

	if (check_mul_overflow(n, size, &bytes))
		return NULL;
	return kmalloc(bytes, M_DRM, flags);
}

static inline void *
kcalloc(size_t n, size_t size, gfp_t flags)
{
	return kmalloc_array(n, size, flags | __GFP_ZERO);
}

/* Both allocation families use the same M_DRM heap on DragonFly. */
static inline void *
kvcalloc(size_t n, size_t size, gfp_t flags)
{
	return kcalloc(n, size, flags);
}

#include <linux/kasan.h>

struct kmem_cache {
	size_t size;
	bool typesafe_by_rcu;
	void (*ctor)(void *);
};

#define SLAB_HWCACHE_ALIGN	0x01UL
#define SLAB_RECLAIM_ACCOUNT	0x02UL
#define SLAB_TYPESAFE_BY_RCU	0x04UL

#define KMEM_CACHE(__struct, flags)				\
	kmem_cache_create(#__struct, sizeof(struct __struct),	\
	__alignof(struct __struct), (flags), NULL)

static inline struct kmem_cache *
kmem_cache_create(const char *name, size_t size, size_t align,
		  unsigned long flags, void (*ctor)(void *))
{
	struct kmem_cache *kc;

	/* SLAB_* cache attributes are not allocation flags. */
	kc = kzalloc(sizeof(*kc), GFP_KERNEL);
	if (kc == NULL)
		return NULL;
	kc->size = size;
	kc->ctor = ctor;
	kc->typesafe_by_rcu = (flags & SLAB_TYPESAFE_BY_RCU) != 0;

	return kc;
}

static inline void
kmem_cache_destroy(struct kmem_cache *kc)
{
	kfree(kc);
}

/* A typesafe cache has no designated rcu member. Keep its entire payload
 * intact for readers, including any links they may still be following. */
static inline size_t
kmem_cache_rcu_offset(const struct kmem_cache *kc)
{
	return roundup2(kc->size, __alignof__(struct rcu_head));
}

static inline void *
kmem_cache_alloc(struct kmem_cache *kc, gfp_t flags)
{
	size_t size = kc->size;
	void *ptr;

	if (kc->typesafe_by_rcu) {
		size_t off = kmem_cache_rcu_offset(kc);

		if (off < size ||
		    check_add_overflow(off, sizeof(struct rcu_head), &size))
			return NULL;
	}
	ptr = kmalloc(size, M_DRM, flags);

	if (ptr != NULL && kc->ctor != NULL)
		kc->ctor(ptr);
	return ptr;
}

static inline void *
kmem_cache_zalloc(struct kmem_cache *kc, gfp_t flags)
{
	return kmem_cache_alloc(kc, flags | __GFP_ZERO);
}

static inline void
kmem_cache_free(struct kmem_cache *kc, void *ptr)
{
	/* kmalloc has no per-type slabs. Defer reuse by unrelated types. */
	if (kc->typesafe_by_rcu && ptr != NULL)
		__kfree_rcu(ptr, (struct rcu_head *)((char *)ptr +
		    kmem_cache_rcu_offset(kc)));
	else
		kfree(ptr);
}

static inline int
kmem_cache_shrink(struct kmem_cache *c)
{
        return 0;
}

#endif	/* _LINUX_SLAB_H_ */
