/* SPDX-License-Identifier: GPL-2.0 OR MIT */
/**************************************************************************
 *
 * Copyright (c) 2006-2009 VMware, Inc., Palo Alto, CA., USA
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sub license, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
 * THE COPYRIGHT HOLDERS, AUTHORS AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM,
 * DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
 * OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
 * USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 **************************************************************************/
/*
 * Authors: Thomas Hellstrom <thellstrom-at-vmware-dot-com>
 */

#define pr_fmt(fmt) "[TTM] " fmt

#include <linux/slab.h>
#include <drm/drm_device.h>
#include <drm/drm_print.h>
#include <linux/debugfs.h>
#include <linux/export.h>
#include <linux/file.h>
#include <linux/module.h>
#include <linux/sched.h>
#include <linux/shmem_fs.h>
#include <drm/drm_cache.h>
#include <drm/drm_device.h>
#include <drm/drm_util.h>
#include <drm/ttm/ttm_backup.h>
#include <drm/ttm/ttm_bo.h>
#include <drm/ttm/ttm_tt.h>

#include "ttm_module.h"
#include "ttm_page_directory.h"

static unsigned long ttm_pages_limit;

MODULE_PARM_DESC(pages_limit, "Limit for the allocated pages");

static unsigned long ttm_dma32_pages_limit;

MODULE_PARM_DESC(dma32_pages_limit, "Limit for the allocated DMA32 pages");

static atomic64_t ttm_pages_allocated;
static atomic64_t ttm_dma32_pages_allocated;

/*
 * Allocates a ttm structure for the given BO.
 */
int ttm_tt_create(struct ttm_buffer_object *bo, bool zero_alloc)
{
	struct ttm_device *bdev = bo->bdev;
	uint32_t page_flags = 0;

	dma_resv_assert_held(bo->base.resv);

	if (bo->ttm)
		return 0;

	switch (bo->type) {
	case ttm_bo_type_device:
		if (zero_alloc)
			page_flags |= TTM_TT_FLAG_ZERO_ALLOC;
		break;
	case ttm_bo_type_kernel:
		break;
	case ttm_bo_type_sg:
		page_flags |= TTM_TT_FLAG_EXTERNAL;
		break;
	default:
		pr_err("Illegal buffer object type\n");
		return -EINVAL;
	}
	bo->ttm = bdev->funcs->ttm_tt_create(bo, page_flags);
	if (unlikely(bo->ttm == NULL))
		return -ENOMEM;

	WARN_ON(bo->ttm->page_flags & TTM_TT_FLAG_EXTERNAL_MAPPABLE &&
		!(bo->ttm->page_flags & TTM_TT_FLAG_EXTERNAL));

	return 0;
}
EXPORT_SYMBOL(ttm_tt_create);

/*
 * Allocates storage for pointers to the pages that back the ttm.
 */
static int ttm_tt_alloc_page_directory(struct ttm_tt *ttm, bool with_dma)
{
	struct ttm_page_directory *dir;
	size_t stride = sizeof(*ttm->pages);

	if (with_dma)
		stride += sizeof(*ttm->dma_address);
	if (!ttm->num_pages || ttm->num_pages > (SIZE_MAX - sizeof(*dir)) / stride)
		return -ENOMEM;

	dir = kvmalloc(sizeof(*dir) + ttm->num_pages * stride, GFP_KERNEL | __GFP_ZERO);
	if (!dir)
		return -ENOMEM;
	ttm->pages = dir->pages;
	if (with_dma)
		ttm->dma_address = (void *)(ttm->pages + ttm->num_pages);

	ttm->orders = kvmalloc_array(ttm->num_pages,
				      sizeof(*ttm->orders),
				      GFP_KERNEL | __GFP_ZERO);
	if (!ttm->orders)
		return -ENOMEM;
	return 0;
}

static int ttm_sg_tt_alloc_page_directory(struct ttm_tt *ttm)
{
	ttm->dma_address = kvmalloc_array(ttm->num_pages, sizeof(*ttm->dma_address),
				    GFP_KERNEL | __GFP_ZERO);
	if (!ttm->dma_address)
		return -ENOMEM;

	return 0;
}

void ttm_tt_destroy(struct ttm_device *bdev, struct ttm_tt *ttm)
{
	bdev->funcs->ttm_tt_destroy(bdev, ttm);
}
EXPORT_SYMBOL(ttm_tt_destroy);

static void ttm_tt_init_fields(struct ttm_tt *ttm,
			       struct ttm_buffer_object *bo,
			       uint32_t page_flags,
			       enum ttm_caching caching,
			       unsigned long extra_pages)
{
	ttm->num_pages = (PAGE_ALIGN(bo->base.size) >> PAGE_SHIFT) + extra_pages;
	ttm->page_flags = page_flags;
	ttm->dma_address = NULL;
	ttm->pages = NULL;
	ttm->orders = NULL;
	ttm->swap_storage = NULL;
	ttm->sg = bo->sg;
	ttm->caching = caching;
	ttm->restore = NULL;
	ttm->backup = NULL;
	ttm->dmat = bo->bdev->dmat;
	ttm->map = NULL;
	ttm->segs = NULL;
}

int ttm_tt_init(struct ttm_tt *ttm, struct ttm_buffer_object *bo,
		uint32_t page_flags, enum ttm_caching caching,
		unsigned long extra_pages)
{
	ttm_tt_init_fields(ttm, bo, page_flags, caching, extra_pages);

	if (ttm_tt_alloc_page_directory(ttm, false)) {
		ttm_tt_fini(ttm);
		pr_err("Failed allocating page table\n");
		return -ENOMEM;
	}
	return 0;
}
EXPORT_SYMBOL(ttm_tt_init);

void ttm_tt_fini(struct ttm_tt *ttm)
{
	WARN_ON(ttm->page_flags & TTM_TT_FLAG_PRIV_POPULATED);

	if (ttm->swap_storage)
		vm_object_deallocate(ttm->swap_storage);
	ttm->swap_storage = NULL;

	if (ttm->backup) {
		ttm_backup_fini(ttm->backup);
		ttm->backup = NULL;
	}

	if (ttm->pages)
		kvfree(ttm_page_directory(ttm));
	else
		kvfree(ttm->dma_address);
	kvfree(ttm->orders);
	ttm->pages = NULL;
	ttm->dma_address = NULL;
	ttm->orders = NULL;


}
EXPORT_SYMBOL(ttm_tt_fini);

int ttm_sg_tt_init(struct ttm_tt *ttm, struct ttm_buffer_object *bo,
		   uint32_t page_flags, enum ttm_caching caching)
{
	int ret;

	ttm_tt_init_fields(ttm, bo, page_flags, caching, 0);

	if (page_flags & TTM_TT_FLAG_EXTERNAL)
		ret = ttm_sg_tt_alloc_page_directory(ttm);
	else
		ret = ttm_tt_alloc_page_directory(ttm, true);
	if (ret) {
		ttm_tt_fini(ttm);
		pr_err("Failed allocating page table\n");
		return -ENOMEM;
	}

	return 0;
}
EXPORT_SYMBOL(ttm_sg_tt_init);

int ttm_tt_swapin(struct ttm_tt *ttm)
{
	int ret;

	for (unsigned long i = 0; i < ttm->num_pages; i++) {
		ret = ttm_backup_copy_page(ttm->swap_storage, ttm->pages[i],
		    i + 1, false);
		if (ret)
			return ret;
	}
	ttm_backup_fini(ttm->swap_storage);
	ttm->swap_storage = NULL;
	ttm->page_flags &= ~(TTM_TT_FLAG_SWAPPED | TTM_TT_FLAG_BACKED_UP);
	return 0;
}

long ttm_tt_backup(struct ttm_device *bdev, struct ttm_tt *tt,
		   const struct ttm_backup_flags flags)
{
	int ret;

	if (flags.purge) {
		if (!ttm_tt_is_populated(tt) || (tt->page_flags & TTM_TT_FLAG_EXTERNAL))
			return -EINVAL;
		ttm_tt_unpopulate(bdev, tt);
		return tt->num_pages;
	}
	ret = ttm_tt_swapout(bdev, tt, GFP_KERNEL);

	if (ret > 0)
		tt->page_flags |= TTM_TT_FLAG_BACKED_UP;
	return ret;
}

int ttm_tt_restore(struct ttm_device *bdev, struct ttm_tt *tt,
		   const struct ttm_operation_ctx *ctx)
{
	struct ttm_operation_ctx local = *ctx;

	return ttm_tt_populate(bdev, tt, &local);
}
EXPORT_SYMBOL(ttm_tt_restore);

int ttm_tt_swapout(struct ttm_device *bdev, struct ttm_tt *ttm,
		   gfp_t gfp_flags)
{
	vm_object_t obj;
	s64 ret;

	if (!ttm_tt_is_populated(ttm) || (ttm->page_flags & TTM_TT_FLAG_EXTERNAL))
		return -EINVAL;
	obj = ttm->backup;
	if (!obj)
		obj = ttm_backup_shmem_create(IDX_TO_OFF(ttm->num_pages));
	if (IS_ERR(obj))
		return PTR_ERR(obj);
	for (unsigned long i = 0; i < ttm->num_pages; i++) {
		ret = ttm_backup_backup_page(obj, ttm->pages[i], false, i,
		    gfp_flags, gfp_flags);
		if (ret < 0) {
			/* Never retain a partially populated backup on failure. */
			ttm->backup = NULL;
			ttm_backup_fini(obj);
			return ret;
		}
	}
	ttm_tt_unpopulate(bdev, ttm);
	ttm->backup = NULL;
	ttm->swap_storage = obj;
	ttm->page_flags |= TTM_TT_FLAG_SWAPPED;
	return ttm->num_pages;
}
EXPORT_SYMBOL(ttm_tt_swapout);

int ttm_tt_populate(struct ttm_device *bdev,
		    struct ttm_tt *ttm, struct ttm_operation_ctx *ctx)
{
	int ret;

	if (!ttm)
		return -EINVAL;

	if (ttm_tt_is_populated(ttm))
		return 0;

	if (!(ttm->page_flags & TTM_TT_FLAG_EXTERNAL)) {
		atomic64_add(ttm->num_pages, &ttm_pages_allocated);
		if (bdev->pool.use_dma32)
			atomic64_add(ttm->num_pages,
					&ttm_dma32_pages_allocated);
	}

	while (atomic64_read(&ttm_pages_allocated) > ttm_pages_limit ||
	       atomic64_read(&ttm_dma32_pages_allocated) >
	       ttm_dma32_pages_limit) {

		ret = ttm_global_swapout(ctx, GFP_KERNEL);
		if (ret == 0)
			break;
		if (ret < 0)
			goto error;
	}

	if (bdev->funcs->ttm_tt_populate)
		ret = bdev->funcs->ttm_tt_populate(bdev, ttm, ctx);
	else
		ret = ttm_pool_alloc(&bdev->pool, ttm, ctx);
	if (ret)
		goto error;

	ttm->page_flags |= TTM_TT_FLAG_PRIV_POPULATED;
	ttm->page_flags &= ~TTM_TT_FLAG_BACKED_UP;
	if (unlikely(ttm->page_flags & TTM_TT_FLAG_SWAPPED)) {
		ret = ttm_tt_swapin(ttm);
		if (unlikely(ret != 0)) {
			ttm_tt_unpopulate(bdev, ttm);
			return ret;
		}
	}

	return 0;

error:
	if (!(ttm->page_flags & TTM_TT_FLAG_EXTERNAL)) {
		atomic64_sub(ttm->num_pages, &ttm_pages_allocated);
		if (bdev->pool.use_dma32)
			atomic64_sub(ttm->num_pages,
					&ttm_dma32_pages_allocated);
	}
	return ret;
}

#if IS_ENABLED(CONFIG_DRM_TTM_KUNIT_TEST)
EXPORT_SYMBOL(ttm_tt_populate);
#endif

void ttm_tt_unpopulate(struct ttm_device *bdev, struct ttm_tt *ttm)
{
	if (!ttm_tt_is_populated(ttm))
		return;

	if (bdev->funcs->ttm_tt_unpopulate)
		bdev->funcs->ttm_tt_unpopulate(bdev, ttm);
	else
		ttm_pool_free(&bdev->pool, ttm);

	if (!(ttm->page_flags & TTM_TT_FLAG_EXTERNAL)) {
		atomic64_sub(ttm->num_pages, &ttm_pages_allocated);
		if (bdev->pool.use_dma32)
			atomic64_sub(ttm->num_pages,
					&ttm_dma32_pages_allocated);
	}

	ttm->page_flags &= ~TTM_TT_FLAG_PRIV_POPULATED;
}
EXPORT_SYMBOL(ttm_tt_unpopulate);

#ifdef CONFIG_DEBUG_FS

/* Test the shrinker functions and dump the result */
static int ttm_tt_debugfs_shrink_show(struct seq_file *m, void *data)
{
	struct ttm_operation_ctx ctx = { false, false };

	seq_printf(m, "%d\n", ttm_global_swapout(&ctx, GFP_KERNEL));
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ttm_tt_debugfs_shrink);

#endif


/*
 * ttm_tt_mgr_init - register with the MM shrinker
 *
 * Register with the MM shrinker for swapping out BOs.
 */
void ttm_tt_mgr_init(unsigned long num_pages, unsigned long num_dma32_pages)
{
#ifdef CONFIG_DEBUG_FS
	debugfs_create_file("tt_shrink", 0400, ttm_debugfs_root, NULL,
			    &ttm_tt_debugfs_shrink_fops);
#endif

	if (!ttm_pages_limit)
		ttm_pages_limit = num_pages;

	if (!ttm_dma32_pages_limit)
		ttm_dma32_pages_limit = num_dma32_pages;
}

static void ttm_kmap_iter_tt_map_local(struct ttm_kmap_iter *iter,
				       struct iosys_map *dmap,
				       pgoff_t i, bus_space_tag_t bst)
{
	struct ttm_kmap_iter_tt *iter_tt =
		container_of(iter, typeof(*iter_tt), base);

#ifdef __linux__
	iosys_map_set_vaddr(dmap, kmap_local_page_prot(iter_tt->tt->pages[i],
						       iter_tt->prot));
#else
	iosys_map_set_vaddr(dmap, kmap_atomic_prot(iter_tt->tt->pages[i],
						       iter_tt->prot));
#endif
}

static void ttm_kmap_iter_tt_unmap_local(struct ttm_kmap_iter *iter,
					 struct iosys_map *map, bus_space_tag_t bst)
{
#ifdef __linux__
	kunmap_local(map->vaddr);
#else
	kunmap_atomic(map->vaddr);
#endif
}

static const struct ttm_kmap_iter_ops ttm_kmap_iter_tt_ops = {
	.map_local = ttm_kmap_iter_tt_map_local,
	.unmap_local = ttm_kmap_iter_tt_unmap_local,
	.maps_tt = true,
};

/**
 * ttm_kmap_iter_tt_init - Initialize a struct ttm_kmap_iter_tt
 * @iter_tt: The struct ttm_kmap_iter_tt to initialize.
 * @tt: Struct ttm_tt holding page pointers of the struct ttm_resource.
 *
 * Return: Pointer to the embedded struct ttm_kmap_iter.
 */
struct ttm_kmap_iter *
ttm_kmap_iter_tt_init(struct ttm_kmap_iter_tt *iter_tt,
		      struct ttm_tt *tt)
{
	iter_tt->base.ops = &ttm_kmap_iter_tt_ops;
	iter_tt->tt = tt;
	if (tt)
		iter_tt->prot = ttm_prot_from_caching(tt->caching, PAGE_KERNEL);
	else
		iter_tt->prot = PAGE_KERNEL;

	return &iter_tt->base;
}
EXPORT_SYMBOL(ttm_kmap_iter_tt_init);

unsigned long ttm_tt_pages_limit(void)
{
	return ttm_pages_limit;
}
EXPORT_SYMBOL(ttm_tt_pages_limit);

/**
 * ttm_tt_setup_backup() - Allocate and assign a backup structure for a ttm_tt
 * @tt: The ttm_tt for wich to allocate and assign a backup structure.
 *
 * Assign a backup structure to be used for tt backup. This should
 * typically be done at bo creation, to avoid allocations at shrinking
 * time.
 *
 * Return: 0 on success, negative error code on failure.
 */
int ttm_tt_setup_backup(struct ttm_tt *tt)
{
	struct vm_object *backup;

	if (tt->page_flags & TTM_TT_FLAG_EXTERNAL)
		return -EINVAL;
	backup = ttm_backup_shmem_create(IDX_TO_OFF(tt->num_pages));
	if (IS_ERR(backup))
		return PTR_ERR(backup);

	if (tt->backup)
		ttm_backup_fini(tt->backup);

	tt->backup = backup;
	return 0;
}
EXPORT_SYMBOL(ttm_tt_setup_backup);
