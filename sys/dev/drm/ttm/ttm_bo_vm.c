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
ttm_bo_page(struct ttm_buffer_object *bo, unsigned long i, bool create)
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
	return pfn ? vm_phys_fictitious_to_vm_page(IDX_TO_OFF(pfn), create) : NULL;
}

int
ttm_bo_fault_object_notify(struct ttm_buffer_object *bo, vm_object_t obj,
    vm_ooffset_t offset, int prot, vm_page_t *mres,
    vm_fault_t (*notify)(struct ttm_buffer_object *))
{
	/*
	 * DragonFly vm_fault treats any non-OK device-pager error as a fatal
	 * SIGSEGV/SIGBUS without retrying after caught signal delivery (e.g.
	 * Xwayland SIGALRM timers), so TTM fault waits must be uninterruptible.
	 */
	struct ttm_operation_ctx ctx = { .interruptible = false };
	vm_page_t m;
	unsigned int retries = 0;
	int status = VM_PAGER_ERROR;

	KKASSERT(*mres == NULL);
	if (offset >= bo->base.size)
		return VM_PAGER_BAD;
	vm_object_pip_add(obj, 1);
retry:
	if (ttm_bo_reserve(bo, false, false, NULL))
		goto out;
	if (!ttm_bo_mappable(bo)) {
		status = VM_PAGER_BAD;
		goto unlock;
	}
	if (!bo->resource)
		goto unlock;
	if (notify) {
		/* Placement may change here. Wait for the resulting move below. */
		vm_fault_t ret = notify(bo);

		if (ret == VM_FAULT_NOPAGE || ret == VM_FAULT_RETRY) {
			ttm_bo_unreserve(bo);
			/* A device pager must supply a page before returning OK. */
			if (++retries > 5 * (unsigned int)HZ)
				goto out;
			tsleep(bo, 0, "ttmflt", 1);
			goto retry;
		}
		if (ret) {
			status = ret == VM_FAULT_SIGBUS ? VM_PAGER_BAD : VM_PAGER_ERROR;
			goto unlock;
		}
	}
	/*
	 * Wait for kernel moves and clears before mapping the page.
	 * Userspace rendering may itself depend on this fault completing.
	 */
	if (dma_resv_wait_timeout(bo->base.resv, DMA_RESV_USAGE_KERNEL,
	    ctx.interruptible, 15 * HZ) <= 0 ||
	    ttm_mem_io_reserve(bo->bdev, bo->resource))
		goto unlock;
	if (!bo->resource->bus.is_iomem && ttm_bo_populate(bo, &ctx))
		goto unlock;
	m = ttm_bo_page(bo, OFF_TO_IDX(offset), true);
	if (!m)
		goto unlock;
	if (vm_page_busy_try(m, FALSE)) {
		ttm_bo_unreserve(bo);
		vm_page_sleep_busy(m, FALSE, "ttmvmf");
		goto retry;
	}
	{
		struct ttm_resource *res = bo->resource;
		struct ttm_resource_manager *man;
		vm_memattr_t memattr;

		man = ttm_manager_type(bo->bdev, res->mem_type);
		memattr = ttm_dma_memattr(man->use_tt ? bo->ttm->caching :
		    res->bus.caching);

		if (m->pat_mode != memattr)
			pmap_page_set_memattr(m, memattr);
	}
	m->valid = VM_PAGE_BITS_ALL;
	*mres = m;
	status = VM_PAGER_OK;
unlock:
	ttm_bo_unreserve(bo);
out:
	vm_object_pip_wakeup(obj);
	return status;
}

int
ttm_bo_fault_object(struct ttm_buffer_object *bo, vm_object_t obj,
    vm_ooffset_t offset, int prot, vm_page_t *mres)
{
	return ttm_bo_fault_object_notify(bo, obj, offset, prot, mres, NULL);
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

void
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
	vm_object_t vm_obj;
	unsigned long npages;

	dma_resv_assert_held(bo->base.resv);
	if (!ttm_bo_mappable(bo))
		return;

	npages = PFN_UP(bo->base.size);
	vm_obj = cdev_pager_lookup(&bo->base);
	if (vm_obj != NULL) {
		/*
		 * In-flight faults that already released bo->base.resv keep the
		 * page busy until pmap_enter() finishes. Drain them before
		 * removing PTEs from the pager backing list.
		 */
		if (bo->resource) {
			for (unsigned long i = 0; i < npages; i++) {
				vm_page_t m = ttm_bo_page(bo, i, false);

				if (!m)
					continue;
				vm_page_busy_wait(m, TRUE, "ttmdrn");
				vm_page_wakeup(m);
			}
		}
		vm_object_page_remove(vm_obj, 0, 0, FALSE);
		vm_object_deallocate(vm_obj);
	}

	if (!bo->resource)
		return;
	for (unsigned long i = 0; i < npages; i++) {
		vm_page_t m = ttm_bo_page(bo, i, false);

		if (!m || !(pmap_mapped_sync(m) & (PG_MAPPED | PG_WRITEABLE)))
			continue;
		vm_page_busy_wait(m, TRUE, "ttmunm");
		vm_page_protect(m, VM_PROT_NONE);
		vm_page_wakeup(m);
	}
}
