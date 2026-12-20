/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

#ifndef _DRM_OPENBSD_SYS_POOL_H_
#define _DRM_OPENBSD_SYS_POOL_H_

#include <linux/slab.h>

struct pool {
	struct kmem_cache cache;
};

#ifndef CACHELINESIZE
#define CACHELINESIZE	__VM_CACHELINE_SIZE
#endif

#define PR_WAITOK	GFP_KERNEL
#define PR_NOWAIT	GFP_NOWAIT
#define PR_ZERO		__GFP_ZERO

/* The i915 request and dependency pools have lockless RCU readers. */
#define pool_init(p, sz, align, ipl, flags, name, allocator) do {	\
	_Static_assert((align) <= __VM_CACHELINE_SIZE, "pool alignment"); \
	_Static_assert(((flags) & ~SLAB_TYPESAFE_BY_RCU) == 0,		\
	    "unsupported DRM pool flags");				\
	_Static_assert((allocator) == NULL, "custom DRM pool allocator");	\
	(p)->cache = (struct kmem_cache){ .size = (sz),			\
	    .typesafe_by_rcu = ((flags) & SLAB_TYPESAFE_BY_RCU) != 0 };	\
} while (0)

static inline void *
pool_get(struct pool *p, gfp_t flags)
{
	return kmem_cache_alloc(&p->cache, flags | M_CACHEALIGN);
}

static inline void
pool_put(struct pool *p, void *item)
{
	kmem_cache_free(&p->cache, item);
}

static inline void
pool_destroy(struct pool *p)
{
	/* The embedded cache owns no separate backing store. */
	p->cache.size = 0;
}

#endif
