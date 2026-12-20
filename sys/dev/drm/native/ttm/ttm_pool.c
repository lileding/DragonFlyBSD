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
#include <asm/page.h>
#include <linux/sched/mm.h>

#ifdef CONFIG_X86
#include <asm/set_memory.h>
#endif

#include <drm/ttm/ttm_backup.h>
#include <drm/ttm/ttm_pool.h>
#include <drm/ttm/ttm_tt.h>
#include <drm/ttm/ttm_bo.h>

#include "ttm_page_directory.h"

struct ttm_pool_dma {
	void *vaddr;
	dma_addr_t addr;
};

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
	struct ttm_page_directory *dir = ttm_page_directory(tt);

	for (unsigned long i = 0; i < tt->num_pages; i++) {
		struct vm_page *page = tt->pages[i];

		if (!page)
			continue;
		if (tt->caching != ttm_cached)
			pmap_page_set_memattr(page, VM_MEMATTR_DEFAULT);
		if (dir->dma)
			dma_free_coherent(pool->dev, PAGE_SIZE,
			    dir->dma[i].vaddr, dir->dma[i].addr);
		else {
			if (tt->dma_address)
				dma_unmap_page(pool->dev, tt->dma_address[i],
				    PAGE_SIZE, DMA_BIDIRECTIONAL);
			__free_page(page);
		}
		tt->pages[i] = NULL;
		if (tt->dma_address)
			tt->dma_address[i] = 0;
	}
	kvfree(dir->dma);
	dir->dma = NULL;
}

int
ttm_pool_alloc(struct ttm_pool *pool, struct ttm_tt *tt,
    struct ttm_operation_ctx *ctx)
{
	struct ttm_page_directory *dir;
	gfp_t flags = GFP_KERNEL;
	int ret = -ENOMEM;

	if (!tt->pages || (tt->page_flags & TTM_TT_FLAG_EXTERNAL))
		return -EOPNOTSUPP;
	dir = ttm_page_directory(tt);
	if (pool->use_dma_alloc) {
		dir->dma = kvmalloc_array(tt->num_pages, sizeof(*dir->dma),
		    GFP_KERNEL);
		if (!dir->dma)
			return -ENOMEM;
	}
	if (pool->use_dma32)
		flags |= GFP_DMA32;
	if (tt->page_flags & TTM_TT_FLAG_ZERO_ALLOC)
		flags |= __GFP_ZERO;
	for (unsigned long i = 0; i < tt->num_pages; i++) {
		struct vm_page *page;
		dma_addr_t addr = 0;

		if (dir->dma) {
			struct ttm_pool_dma *dma = &dir->dma[i];

			dma->vaddr = dma_alloc_coherent(pool->dev, PAGE_SIZE,
			    &dma->addr, flags);
			if (!dma->vaddr)
				goto error;
			page = virt_to_page(dma->vaddr);
			if (flags & __GFP_ZERO)
				memset(dma->vaddr, 0, PAGE_SIZE);
			addr = dma->addr;
		} else {
			page = alloc_page(flags);
			if (!page)
				goto error;
			if (tt->dma_address) {
				addr = dma_map_page(pool->dev, page, 0, PAGE_SIZE,
				    DMA_BIDIRECTIONAL);
				if (dma_mapping_error(pool->dev, addr)) {
					__free_page(page);
					ret = -EFAULT;
					goto error;
				}
			}
		}
		if (tt->caching != ttm_cached)
			pmap_page_set_memattr(page,
			    tt->caching == ttm_write_combined ?
			    VM_MEMATTR_WRITE_COMBINING : VM_MEMATTR_UNCACHEABLE);
		tt->pages[i] = page;
		if (tt->dma_address)
			tt->dma_address[i] = addr;
	}
	return 0;

error:
	ttm_pool_free(pool, tt);
	return ret;
}

void
ttm_pool_fini(struct ttm_pool *pool)
{
	memset(pool, 0, sizeof(*pool));
}

int
ttm_pool_mgr_init(unsigned long num_pages)
{
	(void)num_pages;
	return 0;
}

void
ttm_pool_mgr_fini(void)
{
}
