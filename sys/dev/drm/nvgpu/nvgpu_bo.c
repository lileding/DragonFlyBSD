/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 *
 * GEM/TTM buffer objects for the native NVIDIA driver.
 */

#include "nvdrm_nouveau_abi.h"
#include "nvgpu_bo.h"
#include "nvdrm_prime.h"
#include "nvgpu_chip.h"
#include "nvgpu_debug.h"
#include "nvgpu_device.h"
#include "nvgpu_fence.h"
#include "nvgpu_ttm.h"
#include "nvgsp_state.h"
#include "nvgsp_vram.h"

#include <sys/errno.h>
#include <sys/kernel.h>
#include <sys/param.h>
#include <sys/refcount.h>
#include <sys/systm.h>
#include <vm/vm.h>
#include <vm/vm_page.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>

#include <linux/dma-resv.h>
#include <linux/slab.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_device.h>
#include <drm/ttm/ttm_bo.h>
#include <drm/ttm/ttm_device.h>
#include <drm/ttm/ttm_tt.h>
#include <drm/drm_gem.h>
#include <drm/drm_vma_manager.h>
#include <drm/ttm/ttm_placement.h>

struct nvgpu_vm_resv *
nvgpu_vm_resv_alloc(void)
{
	struct nvgpu_vm_resv *vmr;

	vmr = kmalloc(sizeof(*vmr), M_DRM, M_WAITOK | M_ZERO);
	refcount_init(&vmr->refs, 1);
	dma_resv_init(&vmr->resv);
	return (vmr);
}

void
nvgpu_vm_resv_put(struct nvgpu_vm_resv *vmr)
{

	if (refcount_release(&vmr->refs)) {
		dma_resv_fini(&vmr->resv);
		kfree(vmr);
	}
}

static int
nvgpu_errno(int error)
{
	return (error < 0 ? -error : error);
}

bool
nvgpu_bo_is_vram(const struct nvgpu_bo *bo)
{
	return (bo != NULL && bo->ttm_backed && bo->tbo.resource != NULL &&
	    bo->tbo.resource->mem_type == TTM_PL_VRAM);
}

bool
nvgpu_bo_can_share(const struct nvgpu_bo *bo)
{
	return (bo != NULL && !bo->no_share);
}

static bool
nvgpu_bo_is_sysmem_ttm(const struct nvgpu_bo *bo)
{
	if (bo == NULL || !bo->ttm_backed || bo->tbo.resource == NULL ||
	    bo->tbo.ttm == NULL)
		return (false);
	return (bo->tbo.resource->mem_type == TTM_PL_TT ||
	    bo->tbo.resource->mem_type == TTM_PL_SYSTEM);
}

bool
nvgpu_bo_has_sysmem(const struct nvgpu_bo *bo)
{
	return (nvgpu_bo_is_sysmem_ttm(bo));
}

bool
nvgpu_bo_cpu_mappable(const struct nvgpu_bo *bo)
{
	if (bo == NULL)
		return (false);
	if (nvgpu_bo_has_sysmem(bo))
		return (true);
	if (nvgpu_bo_is_vram(bo))
		return (bo->vram_alloc != NULL && bo->tbo.base.dev != NULL &&
		    nvgpu_device_get_bar(bo->tbo.base.dev->dev_private, 1) != NULL);
	return (false);
}

uint64_t
nvgpu_bo_get_mmap_handle(struct nvgpu_bo *bo)
{
	if (bo == NULL || !bo->ttm_backed || !nvgpu_bo_cpu_mappable(bo))
		return (0);
	return (drm_vma_node_offset_addr(&bo->tbo.base.vma_node));
}

void
nvgpu_bo_refresh_ttm_domain(struct nvgpu_bo *bo, uint32_t req_domain)
{
	uint32_t flags = req_domain & ~(NOUVEAU_GEM_DOMAIN_CPU |
	    NOUVEAU_GEM_DOMAIN_VRAM | NOUVEAU_GEM_DOMAIN_GART);

	if (bo == NULL || !bo->ttm_backed || bo->tbo.resource == NULL)
		return;
	switch (bo->tbo.resource->mem_type) {
	case TTM_PL_VRAM:
		bo->domain = flags | NOUVEAU_GEM_DOMAIN_VRAM;
		if (bo->vram_alloc != NULL)
			bo->paddr = nvgsp_vram_alloc_get_paddr(bo->vram_alloc);
		break;
	case TTM_PL_TT:
		bo->domain = flags | NOUVEAU_GEM_DOMAIN_GART;
		bo->paddr = 0;
		break;
	case TTM_PL_SYSTEM:
	default:
		bo->domain = flags | NOUVEAU_GEM_DOMAIN_CPU;
		bo->paddr = 0;
		break;
	}
}

uint8_t
nvgpu_bo_get_gpu_page_shift(const struct nvgpu_bo *bo)
{
	if (bo == NULL || (bo->domain & NOUVEAU_GEM_DOMAIN_VRAM) == 0)
		return (NVGPU_GMMU_SPT_SHIFT);
	if (bo->tbo.base.size >= NVGPU_GMMU_PD0_SIZE &&
	    (bo->paddr & (NVGPU_GMMU_PD0_SIZE - 1)) == 0)
		return (NVGPU_GMMU_PD0_SHIFT);
	if (bo->tbo.base.size < NVGPU_GMMU_LPT_SIZE)
		return (NVGPU_GMMU_SPT_SHIFT);
	if ((bo->paddr & (NVGPU_GMMU_LPT_SIZE - 1)) != 0)
		return (NVGPU_GMMU_SPT_SHIFT);
	return (NVGPU_GMMU_LPT_SHIFT);
}

int
nvgpu_bo_ensure_ttm_populated(struct nvgpu_bo *bo)
{
	struct ttm_operation_ctx ctx = {
		.interruptible = false,
		.no_wait_gpu = false,
	};
	int error;

	if (bo == NULL || !bo->ttm_backed)
		return (0);
	if (!nvgpu_bo_is_sysmem_ttm(bo) || bo->tbo.ttm == NULL)
		return (ENXIO);
	if (ttm_tt_is_populated(bo->tbo.ttm))
		return (0);

	error = ttm_bo_reserve(&bo->tbo, true, false, NULL);
	if (error != 0)
		return (nvgpu_errno(error));
	if (bo->tbo.ttm == NULL)
		error = ENXIO;
	else
		error = nvgpu_errno(ttm_tt_populate(bo->tbo.bdev, bo->tbo.ttm, &ctx));
	ttm_bo_unreserve(&bo->tbo);
	return (error);
}

int
nvgpu_bo_get_paddr_at(const struct nvgpu_bo *bo, uint64_t offset,
    vm_paddr_t *paddr)
{
	struct ttm_tt *dma;
	unsigned long page_index;

	if (bo == NULL || paddr == NULL || offset >= bo->tbo.base.size)
		return (EINVAL);

	if (nvgpu_bo_is_sysmem_ttm(bo)) {
		if (bo->tbo.ttm == NULL)
			return (ENXIO);
		dma = (struct ttm_tt *)bo->tbo.ttm;
		page_index = offset >> PAGE_SHIFT;
		if (page_index >= bo->tbo.ttm->num_pages ||
		    dma->dma_address == NULL || dma->dma_address[page_index] == 0)
			return (ENXIO);
		*paddr = (vm_paddr_t)dma->dma_address[page_index] +
		    (offset & PAGE_MASK);
		return (0);
	}

	if ((bo->domain & NOUVEAU_GEM_DOMAIN_VRAM) != 0) {
		*paddr = bo->paddr + offset;
		return (0);
	}
	return (ENXIO);
}

int
nvgpu_bo_get_paddr_at_mem(const struct nvgpu_bo *bo,
    const struct ttm_resource *mem, uint64_t offset, vm_paddr_t *paddr)
{
	struct nvgsp_vram_alloc *alloc;
	struct ttm_tt *dma;
	unsigned long page_index;

	if (bo == NULL || mem == NULL || paddr == NULL || offset >= bo->tbo.base.size)
		return (EINVAL);
	if (!bo->ttm_backed)
		return (nvgpu_bo_get_paddr_at(bo, offset, paddr));

	switch (mem->mem_type) {
	case TTM_PL_VRAM:
		alloc = nvgpu_ttm_vram_alloc(mem);
		if (alloc == NULL)
			return (ENXIO);
		if (offset >= nvgsp_vram_alloc_get_size(alloc))
			return (EINVAL);
		*paddr = nvgsp_vram_alloc_get_paddr(alloc) + offset;
		return (0);
	case TTM_PL_TT:
	case TTM_PL_SYSTEM:
		if (bo->tbo.ttm == NULL)
			return (ENXIO);
		dma = (struct ttm_tt *)bo->tbo.ttm;
		page_index = offset >> PAGE_SHIFT;
		if (page_index >= bo->tbo.ttm->num_pages ||
		    dma->dma_address == NULL || dma->dma_address[page_index] == 0)
			return (ENXIO);
		*paddr = (vm_paddr_t)dma->dma_address[page_index] +
		    (offset & PAGE_MASK);
		return (0);
	default:
		return (ENXIO);
	}
}

int
nvgpu_bo_get_paddr_run_at(const struct nvgpu_bo *bo, uint64_t offset,
    uint64_t max_size, vm_paddr_t *paddr, uint64_t *run_size)
{
	vm_paddr_t first, next;
	uint64_t limit, run, page_left, chunk;
	int error;

	if (bo == NULL || paddr == NULL || run_size == NULL || max_size == 0 ||
	    offset >= bo->tbo.base.size)
		return (EINVAL);
	limit = MIN(max_size, bo->tbo.base.size - offset);
	if ((bo->domain & NOUVEAU_GEM_DOMAIN_VRAM) != 0) {
		*paddr = bo->paddr + offset;
		*run_size = limit;
		return (0);
	}

	error = nvgpu_bo_get_paddr_at(bo, offset, &first);
	if (error != 0)
		return (error);
	page_left = PAGE_SIZE - (offset & PAGE_MASK);
	run = MIN(limit, page_left);
	while (run < limit) {
		error = nvgpu_bo_get_paddr_at(bo, offset + run, &next);
		if (error != 0)
			return (error);
		if (next != first + run)
			break;
		chunk = MIN(limit - run, (uint64_t)PAGE_SIZE);
		run += chunk;
	}
	*paddr = first;
	*run_size = run;
	return (0);
}

int
nvgpu_bo_get_paddr_run_at_mem(const struct nvgpu_bo *bo,
    const struct ttm_resource *mem, uint64_t offset, uint64_t max_size,
    vm_paddr_t *paddr, uint64_t *run_size)
{
	vm_paddr_t first, next;
	uint64_t limit, run, page_left, chunk;
	int error;

	if (bo == NULL || mem == NULL || paddr == NULL || run_size == NULL ||
	    max_size == 0 || offset >= bo->tbo.base.size)
		return (EINVAL);
	limit = MIN(max_size, bo->tbo.base.size - offset);
	if (bo->ttm_backed && mem->mem_type == TTM_PL_VRAM) {
		error = nvgpu_bo_get_paddr_at_mem(bo, mem, offset, paddr);
		if (error != 0)
			return (error);
		*run_size = limit;
		return (0);
	}
	error = nvgpu_bo_get_paddr_at_mem(bo, mem, offset, &first);
	if (error != 0)
		return (error);
	page_left = PAGE_SIZE - (offset & PAGE_MASK);
	run = MIN(limit, page_left);
	while (run < limit) {
		error = nvgpu_bo_get_paddr_at_mem(bo, mem, offset + run, &next);
		if (error != 0)
			return (error);
		if (next != first + run)
			break;
		chunk = MIN(limit - run, (uint64_t)PAGE_SIZE);
		run += chunk;
	}
	*paddr = first;
	*run_size = run;
	return (0);
}

int
nvgpu_bo_read32(struct nvgpu_bo *bo, uint64_t offset, uint32_t *value)
{
	uint32_t result = 0;
	int error;

	if (bo == NULL || value == NULL || offset > bo->tbo.base.size ||
	    sizeof(*value) > bo->tbo.base.size - offset)
		return (EINVAL);
	error = nvgpu_bo_ensure_ttm_populated(bo);
	if (error != 0)
		return (error);
	if (!nvgpu_bo_has_sysmem(bo))
		return (ENXIO);
	for (uint32_t i = 0; i < sizeof(*value); i++) {
		vm_paddr_t pa;

		error = nvgpu_bo_get_paddr_at(bo, offset + i, &pa);
		if (error != 0)
			return (error);
		result |= (uint32_t)(*(volatile uint8_t *)PHYS_TO_DMAP(pa)) << (i * 8);
	}
	*value = result;
	return (0);
}

struct dma_resv *
nvgpu_bo_get_resv(struct nvgpu_bo *bo)
{
	if (bo->ttm_backed)
		return (bo->tbo.base.resv);
	return (&bo->resv);
}

static int
nvgpu_bo_ttm_pin_record(struct nvgpu_bo *bo, uint32_t *record_count,
    uint32_t *no_evict_record_count, bool set_no_evict, bool *no_evict_pinned)
{
	struct ttm_buffer_object *tbo;
	int error;

	if (no_evict_pinned == NULL)
		return (EINVAL);
	*no_evict_pinned = false;
	if (bo == NULL || !bo->ttm_backed)
		return (0);

	tbo = &bo->tbo;
	error = ttm_bo_reserve(tbo, false, false, NULL);
	if (error != 0)
		return (nvgpu_errno(error));
	if (*record_count == UINT32_MAX ||
	    (set_no_evict && (bo->ttm_pin_count == UINT32_MAX ||
	    *no_evict_record_count == UINT32_MAX))) {
		error = EOVERFLOW;
		goto out_unreserve;
	}

	(*record_count)++;
	if (set_no_evict) {
		if (bo->ttm_pin_count == 0)
			ttm_bo_pin(tbo);
		bo->ttm_pin_count++;
		(*no_evict_record_count)++;
		*no_evict_pinned = true;
	}
	error = 0;

out_unreserve:
	ttm_bo_unreserve(tbo);
	return (error);
}

static int
nvgpu_bo_ttm_unpin_record(struct nvgpu_bo *bo, uint32_t *record_count,
    uint32_t *no_evict_record_count, bool no_evict_pinned)
{
	struct ttm_buffer_object *tbo;
	int error;

	if (bo == NULL || !bo->ttm_backed)
		return (0);
	tbo = &bo->tbo;
	error = ttm_bo_reserve(tbo, false, false, NULL);
	if (error != 0)
		return (nvgpu_errno(error));
	if (*record_count == 0) {
		error = EINVAL;
		goto out_unreserve;
	}
	if (no_evict_pinned) {
		if (*no_evict_record_count == 0 || bo->ttm_pin_count == 0) {
			error = EINVAL;
			goto out_unreserve;
		}
		(*no_evict_record_count)--;
		bo->ttm_pin_count--;
		if (bo->ttm_pin_count == 0)
			ttm_bo_unpin(tbo);
	}
	(*record_count)--;
	error = 0;

out_unreserve:
	ttm_bo_unreserve(tbo);
	return (error);
}

int
nvgpu_bo_vm_bind_pin(struct nvgpu_bo *bo, bool *no_evict_pinned)
{
	return (nvgpu_bo_ttm_pin_record(bo, &bo->vm_bind_pin_count,
	    &bo->vm_bind_no_evict_pin_count, true, no_evict_pinned));
}

int
nvgpu_bo_vm_bind_unpin(struct nvgpu_bo *bo, bool no_evict_pinned)
{
	return (nvgpu_bo_ttm_unpin_record(bo, &bo->vm_bind_pin_count,
	    &bo->vm_bind_no_evict_pin_count, no_evict_pinned));
}

int
nvgpu_bo_scanout_pin(struct nvgpu_bo *bo)
{
	bool no_evict_pinned;

	return (nvgpu_bo_ttm_pin_record(bo, &bo->scanout_pin_count,
	    &bo->scanout_no_evict_pin_count, true, &no_evict_pinned));
}

int
nvgpu_bo_scanout_unpin(struct nvgpu_bo *bo)
{
	return (nvgpu_bo_ttm_unpin_record(bo, &bo->scanout_pin_count,
	    &bo->scanout_no_evict_pin_count, true));
}

int
nvgpu_bo_add_bookkeeping_fence(struct nvgpu_bo *bo,
    struct nvgpu_fence *fence)
{
	struct dma_resv *resv;
	int error;

	if (bo == NULL || fence == NULL)
		return (EINVAL);
	resv = nvgpu_bo_get_resv(bo);
	dma_resv_lock(resv, NULL);
	error = dma_resv_reserve_fences(resv, 1);
	if (error == 0)
		dma_resv_add_fence(resv, &fence->dma, DMA_RESV_USAGE_READ);
	dma_resv_unlock(resv);
	return (nvgpu_errno(error));
}

int
nvgpu_bo_resv_wait(struct nvgpu_bo *bo, bool intr, bool write, bool nowait)
{
	struct dma_resv *resv;
	long ret;

	if (bo == NULL)
		return (EINVAL);
	resv = nvgpu_bo_get_resv(bo);
	if (nowait) {
		if (dma_resv_test_signaled(resv, dma_resv_usage_rw(write)))
			return (0);
		return (EBUSY);
	}
	ret = dma_resv_wait_timeout(resv, dma_resv_usage_rw(write), intr,
	    MAX_SCHEDULE_TIMEOUT);
	if (ret < 0)
		return ((int)-ret);
	if (ret == 0)
		return (ETIME);
	return (0);
}

static void
nvgpu_bo_finalize_from_ttm(struct ttm_buffer_object *tbo)
{
	struct nvgpu_bo *bo = nvgpu_bo_from_ttm(tbo);

	KASSERT(bo->refs == 0, ("finalizing referenced BO"));
	KASSERT(LIST_EMPTY(&bo->vm_mappings),
	    ("destroying BO with live GPUVA mappings"));
	lwkt_token_uninit(&bo->vm_mapping_token);
	dma_resv_fini(&bo->resv);
	drm_gem_object_release(&bo->tbo.base);
	if (bo->vm_resv)
		nvgpu_vm_resv_put(bo->vm_resv);
	kfree(bo);
}

static int
nvgpu_bo_init_ttm(struct nvgpu_device *gpu, struct nvgpu_bo *bo,
    uint64_t size, uint32_t domain, uint32_t align)
{
	struct ttm_place places[3];
	struct ttm_placement placement = {
		.placement = places,
	};
	struct ttm_operation_ctx ctx = {
		.interruptible = false,
		.no_wait_gpu = false,
	};
	struct ttm_device *bdev;
	struct dma_resv *resv = bo->vm_resv ? &bo->vm_resv->resv : NULL;
	uint32_t placement_domain;
	uint32_t page_alignment;
	unsigned int n = 0;
	int error;

	bdev = nvgpu_ttm_get_bo_device(gpu);
	if (bdev == NULL) {
		nvgpu_bo_finalize_from_ttm(&bo->tbo);
		return (ENODEV);
	}

	placement_domain = domain & (NOUVEAU_GEM_DOMAIN_CPU |
	    NOUVEAU_GEM_DOMAIN_VRAM | NOUVEAU_GEM_DOMAIN_GART);
	if (placement_domain == 0)
		placement_domain = NOUVEAU_GEM_DOMAIN_GART;
	if ((placement_domain & NOUVEAU_GEM_DOMAIN_VRAM) != 0) {
		places[n].fpfn = 0;
		places[n].lpfn = 0;
		places[n].mem_type = TTM_PL_VRAM;
		places[n].flags = 0;
		n++;
	}
	if ((placement_domain & NOUVEAU_GEM_DOMAIN_GART) != 0) {
		places[n].fpfn = 0;
		places[n].lpfn = 0;
		places[n].mem_type = TTM_PL_TT;
		places[n].flags = 0;
		n++;
	}
	if ((placement_domain & NOUVEAU_GEM_DOMAIN_CPU) != 0) {
		places[n].fpfn = 0;
		places[n].lpfn = 0;
		places[n].mem_type = TTM_PL_SYSTEM;
		places[n].flags = 0;
		n++;
	}
	placement.num_placement = n;

	bo->ttm_backed = true;
	bo->preferred_domain = placement_domain;
	bo->domain = domain;
	page_alignment = 1;
	if (align > PAGE_SIZE)
		page_alignment = howmany(align, PAGE_SIZE);
	if ((placement_domain & NOUVEAU_GEM_DOMAIN_VRAM) != 0) {
		if (size >= NVGPU_GMMU_PD0_SIZE)
			page_alignment = MAX(page_alignment,
			    NVGPU_GMMU_PD0_SIZE >> PAGE_SHIFT);
		else if (size >= NVGPU_GMMU_LPT_SIZE)
			page_alignment = MAX(page_alignment,
			    NVGPU_GMMU_LPT_SIZE >> PAGE_SHIFT);
	}
	if (resv) {
		error = dma_resv_lock(resv, NULL);
		if (error) {
			nvgpu_bo_finalize_from_ttm(&bo->tbo);
			return nvgpu_errno(error);
		}
	}
	error = ttm_bo_init_reserved(bdev, &bo->tbo, ttm_bo_type_device,
	    &placement, page_alignment, &ctx, NULL, resv,
	    nvgpu_bo_finalize_from_ttm);
	if (error == 0) {
		/* Keep the original driver's permanent NO_EVICT policy. */
		ttm_bo_pin(&bo->tbo);
		bo->refs = 1;
		nvgpu_bo_refresh_ttm_domain(bo, domain);
		ttm_bo_unreserve(&bo->tbo);
	} else if (resv) {
		/* TTM drops the failed BO, but leaves external locks to us. */
		dma_resv_unlock(resv);
	}
	return (nvgpu_errno(error));
}

static const struct drm_gem_object_funcs nvgpu_gem_funcs = {
	.free = nvgpu_bo_release_by_gem,
	.export = nvdrm_prime_export,
	.vm_ops = &nvgpu_ttm_pager_ops,
};

static struct nvgpu_bo *
nvgpu_bo_create(struct drm_device *ddev, struct nvgpu_vm_resv *vm_resv,
    uint64_t size, uint32_t domain,
    uint32_t align, uint32_t tile_mode, uint32_t tile_flags)
{
	struct nvgpu_device *gpu = ddev->dev_private;
	struct nvgpu_bo *bo;
	int error;

	size = roundup(size, PAGE_SIZE);
	if (size == 0)
		return (NULL);
	bo = kzalloc(sizeof(*bo), GFP_KERNEL);
	if (bo == NULL)
		return (NULL);
	dma_resv_init(&bo->resv);
	lwkt_token_init(&bo->vm_mapping_token, "nvgbo");
	LIST_INIT(&bo->vm_mappings);
	bo->tbo.base.funcs = &nvgpu_gem_funcs;
	drm_gem_private_object_init(ddev, &bo->tbo.base, size);
	bo->tile_mode = tile_mode;
	bo->tile_flags = tile_flags;
	bo->no_share = (domain & NOUVEAU_GEM_DOMAIN_NO_SHARE) != 0;

	if (bo->no_share) {
		refcount_acquire(&vm_resv->refs);
		bo->vm_resv = vm_resv;
	}
	error = nvgpu_bo_init_ttm(gpu, bo, size, domain, align);
	if (error != 0) {
		nvgpu_log(NVGPU_LOG_INFO,
		    "BO TTM create failed error=%d domain=0x%x size=0x%llx\n",
		    error, domain, (unsigned long long)size);
		return (NULL);
	}
	return (bo);
}

void
nvgpu_bo_release_by_gem(struct drm_gem_object *obj)
{
	if (obj == NULL)
		return;
	nvgpu_bo_release(nvgpu_bo_from_gem(obj));
}

int
nvgpu_bo_create_handle(struct nvgpu_device *device,
    struct nvgpu_vm_resv *vm_resv, struct drm_file *file,
    const struct nvgpu_bo_create_args *args, struct nvgpu_bo_info *info)
{
	struct drm_device *ddev;
	struct nvgpu_bo *bo;
	uint32_t req_domain;
	uint32_t create_domain;
	uint32_t handle = 0;
	bool mappable_req;
	int error;

	if (device == NULL || vm_resv == NULL || file == NULL || args == NULL ||
	    info == NULL)
		return (EINVAL);
	ddev = nvgpu_device_get_drm_dev(device);
	if (ddev == NULL)
		return (ENXIO);

	req_domain = args->domain;
	mappable_req = (req_domain & NOUVEAU_GEM_DOMAIN_MAPPABLE) != 0;
	create_domain = req_domain;
	if (mappable_req && (req_domain & NOUVEAU_GEM_DOMAIN_GART) != 0)
		create_domain = (req_domain & ~NOUVEAU_GEM_DOMAIN_VRAM) |
		    NOUVEAU_GEM_DOMAIN_GART;

	bo = nvgpu_bo_create(ddev, vm_resv, args->size, create_domain, args->align,
	    args->tile_mode, args->tile_flags);
	if (bo == NULL)
		return (ENOMEM);
	if (mappable_req && (bo->domain & NOUVEAU_GEM_DOMAIN_VRAM) != 0 &&
	    !nvgpu_bo_cpu_mappable(bo)) {
		if ((req_domain & NOUVEAU_GEM_DOMAIN_GART) != 0) {
			drm_gem_object_put(&bo->tbo.base);
			bo = nvgpu_bo_create(ddev, vm_resv, args->size,
			    (req_domain & ~NOUVEAU_GEM_DOMAIN_VRAM) |
			    NOUVEAU_GEM_DOMAIN_GART, args->align, args->tile_mode,
			    args->tile_flags);
			if (bo == NULL)
				return (ENOMEM);
		} else {
			drm_gem_object_put(&bo->tbo.base);
			return (ENXIO);
		}
	}

	error = drm_gem_handle_create(file, &bo->tbo.base, &handle);
	if (error != 0) {
		drm_gem_object_put(&bo->tbo.base);
		return (nvgpu_errno(error));
	}

	info->handle = handle;
	info->domain = bo->domain;
	info->size = bo->tbo.base.size;
	info->offset = 0;
	info->map_handle = nvgpu_bo_get_mmap_handle(bo);
	info->tile_mode = bo->tile_mode;
	info->tile_flags = bo->tile_flags;
	drm_gem_object_put(&bo->tbo.base);
	return (0);
}

int
nvgpu_bo_get_info(struct drm_file *file, uint32_t handle,
    struct nvgpu_bo_info *info)
{
	struct drm_gem_object *obj;
	struct nvgpu_bo *bo;

	if (file == NULL || info == NULL)
		return (EINVAL);
	obj = drm_gem_object_lookup(file, handle);
	if (obj == NULL)
		return (ENOENT);
	bo = nvgpu_bo_from_gem(obj);
	info->handle = handle;
	info->domain = bo->domain;
	info->size = obj->size;
	info->offset = 0;
	info->map_handle = nvgpu_bo_get_mmap_handle(bo);
	info->tile_mode = bo->tile_mode;
	info->tile_flags = bo->tile_flags;
	drm_gem_object_put(obj);
	return (0);
}

int
nvgpu_bo_lookup(struct drm_file *file, uint32_t handle, struct nvgpu_bo **out)
{
	struct drm_gem_object *obj;
	struct nvgpu_bo *bo;

	if (file == NULL || out == NULL)
		return (EINVAL);
	obj = drm_gem_object_lookup(file, handle);
	if (obj == NULL)
		return (ENOENT);
	bo = nvgpu_bo_from_gem(obj);
	nvgpu_bo_addref(bo);
	drm_gem_object_put(obj);
	*out = bo;
	return (0);
}

void
nvgpu_bo_addref(struct nvgpu_bo *bo)
{
	u_int refs;

	if (bo == NULL)
		return;
	refs = atomic_fetchadd_int(&bo->refs, 1);
	KASSERT(refs != 0, ("adding reference to released BO"));
}

void
nvgpu_bo_release(struct nvgpu_bo *bo)
{
	u_int refs;

	if (bo == NULL)
		return;
	refs = atomic_fetchadd_int(&bo->refs, -1);
	KASSERT(refs != 0, ("nvgpu BO refs underflow"));
	if (refs != 1)
		return;
	if (bo->ttm_backed) {
		ttm_bo_reserve(&bo->tbo, false, false, NULL);
		ttm_bo_unpin(&bo->tbo);
		ttm_bo_unreserve(&bo->tbo);
		ttm_bo_put(&bo->tbo);
		return;
	}
	(void)nvgpu_bo_resv_wait(bo, false, true, false);
	KASSERT(LIST_EMPTY(&bo->vm_mappings),
	    ("releasing BO with live GPUVA mappings"));
	lwkt_token_uninit(&bo->vm_mapping_token);
	dma_resv_fini(&bo->resv);
	drm_gem_object_release(&bo->tbo.base);
	if (bo->vm_resv)
		nvgpu_vm_resv_put(bo->vm_resv);
	kfree(bo);
}

uint64_t
nvgpu_bo_get_size(const struct nvgpu_bo *bo)
{
	return (bo != NULL ? bo->tbo.base.size : 0);
}
