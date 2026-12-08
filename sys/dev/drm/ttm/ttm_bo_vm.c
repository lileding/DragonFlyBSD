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
#include <drm/drm_phys.h>
#include <drm/drm_print.h>
#include <drm/drm_vma_manager.h>
#include <drm/ttm/ttm_bo.h>
#include <drm/ttm/ttm_tt.h>
#include <vm/vm_pager.h>
#include <vm/vm_page2.h>

/* Hold GEM through cdev_pager_allocate. The driver's constructor takes
 * the logical BO reference that survives the last handle close. */
int
ttm_bo_mmap(struct file *fp, struct vm_area_struct *vma, struct ttm_device *bdev)
{
	struct drm_vma_offset_node *node;
	struct drm_gem_object *obj = NULL;
	struct drm_vma_offset_manager *mgr = bdev->vma_manager;

	if (vma->vm_end <= vma->vm_start || (vma->vm_start & PAGE_MASK))
		return -EINVAL;
	drm_vma_offset_lock_lookup(mgr);
	node = drm_vma_offset_exact_lookup_locked(mgr, vma->vm_pgoff,
	    PFN_UP(vma->vm_end - vma->vm_start));
	if (node) {
		obj = container_of(node, struct drm_gem_object, vma_node);
		if (!kref_get_unless_zero(&obj->refcount))
			obj = NULL;
	}
	drm_vma_offset_unlock_lookup(mgr);
	if (!obj)
		return -EINVAL;
	if (!drm_vma_node_is_allowed(node, fp->private_data)) {
		drm_gem_object_put(obj);
		return -EACCES;
	}
	vma->vm_private_data = container_of(obj, struct ttm_buffer_object, base);
	return 0;
}

/* Only the exporter may manage CPU mappings of non-mappable imports. */
static bool
ttm_bo_mappable(struct ttm_buffer_object *bo)
{
	return !bo->ttm || !(bo->ttm->page_flags & TTM_TT_FLAG_EXTERNAL) ||
	    (bo->ttm->page_flags & TTM_TT_FLAG_EXTERNAL_MAPPABLE);
}

static vm_page_t
ttm_bo_page(struct ttm_buffer_object *bo, unsigned long i)
{
	unsigned long pfn;

	if (!bo->resource->bus.is_iomem) {
		if (!bo->ttm || !bo->ttm->pages || i >= bo->ttm->num_pages ||
		    !ttm_tt_is_populated(bo->ttm))
			return NULL;
		return (vm_page_t)bo->ttm->pages[i];
	}
	if (bo->bdev->funcs->io_mem_pfn)
		pfn = bo->bdev->funcs->io_mem_pfn(bo, i);
	else
		pfn = atop(bo->resource->bus.offset) + i;
	return pfn ? vm_phys_fictitious_to_vm_page(IDX_TO_OFF(pfn)) : NULL;
}

int
ttm_bo_fault_object(struct ttm_buffer_object *bo, vm_object_t obj,
    vm_ooffset_t offset, int prot, vm_page_t *mres)
{
	struct ttm_operation_ctx ctx = { .interruptible = true };
	vm_page_t m;
	int status = VM_PAGER_ERROR;

	KKASSERT(*mres == NULL);
	if (offset >= bo->base.size)
		return VM_PAGER_BAD;
	vm_object_pip_add(obj, 1);
retry:
	if (ttm_bo_reserve(bo, true, false, NULL))
		goto out;
	if (!ttm_bo_mappable(bo)) {
		status = VM_PAGER_BAD;
		goto unlock;
	}
	if (!bo->resource || ttm_bo_wait_ctx(bo, &ctx) ||
	    ttm_mem_io_reserve(bo->bdev, bo->resource))
		goto unlock;
	if (!bo->resource->bus.is_iomem && ttm_bo_populate(bo, &ctx))
		goto unlock;
	m = ttm_bo_page(bo, OFF_TO_IDX(offset));
	if (!m)
		goto unlock;
	if (vm_page_busy_try(m, FALSE)) {
		ttm_bo_unreserve(bo);
		vm_page_sleep_busy(m, FALSE, "ttmvmf");
		goto retry;
	}
	pmap_page_set_memattr(m, ttm_io_prot(bo, bo->resource,
	    VM_MEMATTR_WRITE_BACK));
	m->valid = VM_PAGE_BITS_ALL;
	*mres = m;
	status = VM_PAGER_OK;
unlock:
	ttm_bo_unreserve(bo);
out:
	vm_object_pip_wakeup(obj);
	return status;
}

static int
ttm_bo_vm_fault_dfly(vm_object_t vm, vm_ooffset_t offset, int prot,
    vm_page_t *mres)
{
	struct drm_gem_object *gem = vm->handle;
	struct ttm_buffer_object *bo =
	    container_of(gem, struct ttm_buffer_object, base);

	return ttm_bo_fault_object(bo, vm, offset, prot, mres);
}

static void
ttm_bo_vm_dtor(void *handle)
{
	struct drm_gem_object *gem = handle;
	struct ttm_buffer_object *bo =
	    container_of(gem, struct ttm_buffer_object, base);

	if (ttm_bo_reserve(bo, false, true, NULL) == 0) {
		ttm_bo_unmap_virtual(bo);
		ttm_bo_unreserve(bo);
	}
	drm_gem_pager_dtor(gem);
}

const struct cdev_pager_ops ttm_bo_vm_ops = {
	.cdev_pg_ctor = drm_gem_pager_ctor,
	.cdev_pg_dtor = ttm_bo_vm_dtor,
	.cdev_pg_fault = ttm_bo_vm_fault_dfly,
};

void
ttm_bo_release_mmap(struct ttm_buffer_object *bo)
{
	dma_resv_assert_held(bo->base.resv);
	if (!ttm_bo_mappable(bo))
		return;
	for (unsigned long i = 0; i < PFN_UP(bo->base.size); i++) {
		vm_page_t m = ttm_bo_page(bo, i);

		if (!m || !(pmap_mapped_sync(m) & (PG_MAPPED | PG_WRITEABLE)))
			continue;
		vm_page_busy_wait(m, TRUE, "ttmunm");
		vm_page_protect(m, VM_PROT_NONE);
		vm_page_wakeup(m);
	}
}
