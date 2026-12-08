// SPDX-License-Identifier: GPL-2.0 OR MIT
/*
 * Copyright 2020 Advanced Micro Devices, Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * Authors: Christian König
 */

/* Pooling of allocated pages is necessary because changing the caching
 * attributes on x86 of the linear mapping requires a costly cross CPU TLB
 * invalidate for those addresses.
 *
 * Additional to that allocations from the DMA coherent API are pooled as well
 * cause they are rather slow compared to alloc_pages+map.
 */

#include <linux/slab.h>
#include <drm/drm_device.h>
#include <drm/drm_print.h>
#include <linux/export.h>
#include <linux/module.h>
#include <linux/dma-mapping.h>
#include <linux/debugfs.h>
#include <linux/highmem.h>
#include <linux/sched/mm.h>

#ifdef CONFIG_X86
#include <asm/set_memory.h>
#endif

#include <drm/ttm/ttm_backup.h>
#include <drm/ttm/ttm_pool.h>
#include <drm/ttm/ttm_tt.h>
#include <drm/ttm/ttm_bo.h>

#include "ttm_module.h"


/* Leave reclamation and zeroing to the native VM rather than retaining
 * a second cache of wired pages outside its page queues. */
void
ttm_pool_init(struct ttm_pool *pool, struct device *dev, int nid,
    bool use_dma_alloc, bool use_dma32)
{
	pool->dev = dev;
	pool->nid = nid;
	pool->use_dma_alloc = use_dma_alloc;
	pool->use_dma32 = use_dma32;
}

void
ttm_pool_free(struct ttm_pool *pool, struct ttm_tt *tt)
{
	for (unsigned long i = 0; i < tt->num_pages; i++) {
		struct page *page = tt->pages[i];

		if (!page)
			continue;
		if (tt->caching != ttm_cached)
			pmap_page_set_memattr((vm_page_t)page, VM_MEMATTR_DEFAULT);
		__free_page(page);
		tt->pages[i] = NULL;
		if (tt->dma_address)
			tt->dma_address[i] = 0;
	}
}

int
ttm_pool_alloc(struct ttm_pool *pool, struct ttm_tt *tt,
    struct ttm_operation_ctx *ctx)
{
	gfp_t flags = GFP_KERNEL;

	if (!tt->pages || pool->use_dma_alloc)
		return -EOPNOTSUPP;
	if (pool->use_dma32)
		flags |= GFP_DMA32;
	if (tt->page_flags & TTM_TT_FLAG_ZERO_ALLOC)
		flags |= __GFP_ZERO;
	for (unsigned long i = 0; i < tt->num_pages; i++) {
		struct page *page = alloc_page(flags);

		if (!page) {
			ttm_pool_free(pool, tt);
			return -ENOMEM;
		}
		if (tt->caching != ttm_cached)
			pmap_page_set_memattr((vm_page_t)page,
			    tt->caching == ttm_write_combined ?
			    VM_MEMATTR_WRITE_COMBINING : VM_MEMATTR_UNCACHEABLE);
		tt->pages[i] = page;
		if (tt->dma_address)
			tt->dma_address[i] = VM_PAGE_TO_PHYS((vm_page_t)page);
	}
	return 0;
}

void
ttm_pool_fini(struct ttm_pool *pool)
{
	memset(pool, 0, sizeof(*pool));
}
