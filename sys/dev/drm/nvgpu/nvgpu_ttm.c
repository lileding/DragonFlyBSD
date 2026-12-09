/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * TTM device glue for the native NVIDIA GPU driver.
 */

#include "nvdrm_nouveau_abi.h"
#include "nvgpu_ttm.h"
#include "nvgpu_bo.h"
#include "nvgpu_debug.h"
#include "nvgpu_device.h"
#include "nvgpu_unload.h"
#include "nvgsp_bar.h"
#include "nvgsp_state.h"
#include "nvgsp_vram.h"

#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/rman.h>
#include <sys/systm.h>
#include <vm/vm.h>
#include <vm/vm_pager.h>
#include <machine/atomic.h>

#include <asm/page.h>
#include <linux/highmem.h>
#include <linux/io.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_device.h>
#include <drm/ttm/ttm_bo.h>
#include <drm/ttm/ttm_device.h>
#include <drm/ttm/ttm_tt.h>
#include <drm/ttm/ttm_placement.h>

#include <drm/ttm/ttm_range_manager.h>
#include <drm/ttm/ttm_pool.h>
#define NVGPU_TTM_MOVE_BAR1_CHUNK_SIZE	(8ULL << 20)
#define NVGPU_TTM_LPT_PAGE_SIZE		(64ULL << 10)
#define NVGPU_TTM_PD0_PAGE_SIZE		(2ULL << 20)

struct nvgpu_ttm {
	struct nvgpu_device *gpu;
	struct ttm_device bdev;
	struct ttm_resource_manager vram;
	bool tt_initialized;
	bool vram_initialized;
};

struct nvgpu_ttm_dma {
	void *kva;
	bus_addr_t paddr;
	bus_size_t size;
	bus_dma_tag_t tag;
	bus_dmamap_t map;
};

struct nvgpu_ttm_tt {
	struct ttm_tt ttm;
	struct nvgpu_ttm_dma contig;
	bus_size_t contig_alignment;
	bool prefer_contig;
	bool contig_populated;
};

static struct nvgpu_ttm *
nvgpu_ttm_from_bdev(struct ttm_device *bdev)
{
	return (container_of(bdev, struct nvgpu_ttm, bdev));
}

static void
nvgpu_ttm_dma_capture_paddr(void *arg, bus_dma_segment_t *segs, int nseg,
    int error)
{
	bus_addr_t *paddr = arg;

	if (error != 0)
		return;
	KKASSERT(nseg == 1);
	*paddr = segs[0].ds_addr;
}

static int
nvgpu_ttm_dma_alloc(struct nvgpu_device *gpu, bus_size_t size,
    bus_size_t alignment, struct nvgpu_ttm_dma *out)
{
	device_t dev = nvgpu_device_get_newbus_dev(gpu);
	void *kva = NULL;
	bus_dma_tag_t tag = NULL;
	bus_dmamap_t map = NULL;
	bus_addr_t paddr = 0;

	if (bus_dma_tag_create(bus_get_dma_tag(dev), alignment, 0,
	    BUS_SPACE_MAXADDR, BUS_SPACE_MAXADDR, size, 1, size, 0,
	    &tag) != 0)
		return (ENOMEM);
	if (bus_dmamem_alloc(tag, &kva, BUS_DMA_WAITOK | BUS_DMA_ZERO,
	    &map) != 0) {
		bus_dma_tag_destroy(tag);
		return (ENOMEM);
	}
	if (bus_dmamap_load(tag, map, kva, size, nvgpu_ttm_dma_capture_paddr,
	    &paddr, BUS_DMA_WAITOK) != 0) {
		bus_dmamem_free(tag, kva, map);
		bus_dma_tag_destroy(tag);
		return (ENOMEM);
	}
	out->kva = kva;
	out->paddr = paddr;
	out->size = size;
	out->tag = tag;
	out->map = map;
	return (0);
}

static void
nvgpu_ttm_dma_free(struct nvgpu_ttm_dma *mem)
{
	if (mem->kva == NULL)
		return;
	bus_dmamap_unload(mem->tag, mem->map);
	bus_dmamem_free(mem->tag, mem->kva, mem->map);
	bus_dma_tag_destroy(mem->tag);
	mem->kva = NULL;
	mem->paddr = 0;
	mem->size = 0;
	mem->tag = NULL;
	mem->map = NULL;
}

static void
nvgpu_ttm_tt_destroy(struct ttm_device *bdev, struct ttm_tt *ttm)
{
	struct nvgpu_ttm_tt *ntt = container_of(ttm, struct nvgpu_ttm_tt, ttm);

	ttm_tt_fini(ttm);
	kfree(ntt);
}

static struct ttm_tt *
nvgpu_ttm_tt_create(struct ttm_buffer_object *tbo, uint32_t page_flags)
{
	struct nvgpu_bo *bo = nvgpu_bo_from_ttm(tbo);
	struct nvgpu_ttm_tt *ntt;
	uint64_t alignment;

	ntt = kzalloc(sizeof(*ntt), GFP_KERNEL);
	if (ntt == NULL)
		return (NULL);
	if (ttm_sg_tt_init(&ntt->ttm, tbo, page_flags, ttm_cached) != 0) {
		kfree(ntt);
		return (NULL);
	}
	alignment = (uint64_t)tbo->page_alignment << PAGE_SHIFT;
	if ((bo->domain & NOUVEAU_GEM_DOMAIN_GART) != 0 &&
	    alignment >= NVGPU_TTM_LPT_PAGE_SIZE &&
	    PFN_UP(tbo->base.size) >= (NVGPU_TTM_LPT_PAGE_SIZE >> PAGE_SHIFT)) {
		ntt->prefer_contig = true;
		ntt->contig_alignment = (bus_size_t)alignment;
	}
	return (&ntt->ttm);
}

static int
nvgpu_ttm_tt_populate_contig(struct nvgpu_ttm *nvttm,
    struct nvgpu_ttm_tt *ntt)
{
	struct ttm_tt *ttm = &ntt->ttm;
	bus_size_t size = (bus_size_t)ttm->num_pages << PAGE_SHIFT;
	int error;

	if (!ntt->prefer_contig || ntt->contig_populated ||
	    ttm->num_pages > (ULONG_MAX >> PAGE_SHIFT))
		return (EINVAL);

	error = nvgpu_ttm_dma_alloc(nvttm->gpu, size, ntt->contig_alignment,
	    &ntt->contig);
	if (error != 0)
		return (error);

	for (unsigned long i = 0; i < ttm->num_pages; i++) {
		struct page *page;
		vm_paddr_t paddr = (vm_paddr_t)ntt->contig.paddr +
		    ((vm_paddr_t)i << PAGE_SHIFT);

		page = (struct page *)PHYS_TO_VM_PAGE(paddr);
		ttm->pages[i] = page;
		ntt->ttm.dma_address[i] = (dma_addr_t)paddr;
	}

	ntt->contig_populated = true;
	return (0);
}

static int
nvgpu_ttm_tt_populate(struct ttm_device *bdev, struct ttm_tt *ttm,
    struct ttm_operation_ctx *ctx)
{
	struct nvgpu_ttm_tt *ntt = container_of(ttm, struct nvgpu_ttm_tt, ttm);

	if (ntt->prefer_contig &&
	    nvgpu_ttm_tt_populate_contig(nvgpu_ttm_from_bdev(bdev), ntt) == 0)
		return (0);
	return (ttm_pool_alloc(&bdev->pool, ttm, ctx));
}

static void
nvgpu_ttm_tt_unpopulate(struct ttm_device *bdev, struct ttm_tt *ttm)
{
	struct nvgpu_ttm_tt *ntt = container_of(ttm, struct nvgpu_ttm_tt, ttm);

	if (!ntt->contig_populated) {
		ttm_pool_free(&bdev->pool, ttm);
		return;
	}
	for (unsigned long i = 0; i < ttm->num_pages; i++) {
		ttm->pages[i] = NULL;
		ttm->dma_address[i] = 0;
	}
	nvgpu_ttm_dma_free(&ntt->contig);
	ntt->contig_populated = false;
}

struct nvgpu_vram_resource {
	struct ttm_resource base;
	struct nvgsp_vram_alloc *alloc;
};

struct nvgsp_vram_alloc *
nvgpu_ttm_vram_alloc(const struct ttm_resource *res)
{
	return (container_of(res, struct nvgpu_vram_resource, base)->alloc);
}

static int
nvgpu_ttm_vram_man_get_node(struct ttm_resource_manager *man,
    struct ttm_buffer_object *tbo, const struct ttm_place *place,
    struct ttm_resource **result)
{
	struct nvgpu_vram_resource *res;
	struct nvgpu_ttm *ttm = nvgpu_ttm_from_bdev(man->bdev);
	struct nvgpu_bo *bo = nvgpu_bo_from_ttm(tbo);
	struct nvgsp_vram_alloc *alloc;
	uint64_t align;
	uint64_t base;
	uint64_t start;
	uint64_t lpfn;
	uint64_t size;

	size = tbo->base.size;
	align = MAX(1U, tbo->page_alignment) * (uint64_t)PAGE_SIZE;
	if (size >= NVGPU_TTM_LPT_PAGE_SIZE && align < NVGPU_TTM_LPT_PAGE_SIZE)
		align = NVGPU_TTM_LPT_PAGE_SIZE;
	base = nvgsp_state_get_fb_usable_base(ttm->gpu);
	lpfn = place->lpfn != 0 ? place->lpfn : man->size;

	alloc = nvgsp_vram_alloc_gem(ttm->gpu, size, align, bo);
	if (alloc == NULL)
		return (-ENOSPC);
	if (nvgsp_vram_alloc_get_paddr(alloc) < base ||
	    ((nvgsp_vram_alloc_get_paddr(alloc) - base) & (PAGE_SIZE - 1)) != 0) {
		nvgsp_vram_free_gem(ttm->gpu, alloc, bo);
		return (-ENOSPC);
	}

	start = (nvgsp_vram_alloc_get_paddr(alloc) - base) >> PAGE_SHIFT;
	if (start < place->fpfn || start + PFN_UP(size) > lpfn) {
		nvgsp_vram_free_gem(ttm->gpu, alloc, bo);
		return (-ENOSPC);
	}

	res = kzalloc(sizeof(*res), GFP_KERNEL);
	if (!res) {
		nvgsp_vram_free_gem(ttm->gpu, alloc, bo);
		return (-ENOMEM);
	}
	ttm_resource_init(tbo, place, &res->base);
	res->base.start = start;
	res->alloc = alloc;
	*result = &res->base;
	bo->vram_alloc = alloc;
	bo->paddr = nvgsp_vram_alloc_get_paddr(alloc);
	return (0);
}

static void
nvgpu_ttm_vram_man_put_node(struct ttm_resource_manager *man,
    struct ttm_resource *mem)
{
	struct nvgpu_ttm *ttm = nvgpu_ttm_from_bdev(man->bdev);
	struct nvgsp_vram_alloc *alloc;
	struct nvgpu_bo *bo;

	alloc = nvgpu_ttm_vram_alloc(mem);
	bo = nvgsp_vram_alloc_get_owner(alloc);
	if (bo != NULL && bo->vram_alloc == alloc) {
		bo->vram_alloc = NULL;
		if (bo->paddr == nvgsp_vram_alloc_get_paddr(alloc))
			bo->paddr = 0;
	}
	nvgsp_vram_free_gem(ttm->gpu, alloc, bo);
	ttm_resource_fini(man, mem);
	kfree(container_of(mem, struct nvgpu_vram_resource, base));
}

static void
nvgpu_ttm_vram_man_debug(struct ttm_resource_manager *man,
    struct drm_printer *printer)
{
	drm_printf(printer, "nvgpu vram manager: size=%llu pages\n",
	    (unsigned long long)man->size);
}

static const struct ttm_resource_manager_func nvgpu_ttm_vram_manager_func = {
	.alloc = nvgpu_ttm_vram_man_get_node,
	.free = nvgpu_ttm_vram_man_put_node,
	.debug = nvgpu_ttm_vram_man_debug,
};

static int
nvgpu_ttm_move_chunk_copy_page(struct ttm_tt *ttm, void *iomap,
    unsigned long page_index, unsigned long chunk_page, bool vram_to_sysmem)
{
	struct page *page;
	void *kva;
	void *io_page;

	if (ttm == NULL || ttm->pages == NULL || page_index >= ttm->num_pages)
		return (-ENXIO);
	page = ttm->pages[page_index];
	if (page == NULL)
		return (-ENOMEM);

	io_page = (uint8_t *)iomap + (chunk_page << PAGE_SHIFT);
	kva = kmap(page);
	if (kva == NULL)
		return (-ENOMEM);
	if (vram_to_sysmem)
		memcpy_fromio(kva, io_page, PAGE_SIZE);
	else
		memcpy_toio(io_page, kva, PAGE_SIZE);
	kunmap(page);
	return (0);
}

static int
nvgpu_ttm_move_chunked_bar1(struct ttm_buffer_object *tbo,
    struct ttm_operation_ctx *ctx, struct ttm_resource *new_mem)
{
	struct nvgpu_bo *bo = nvgpu_bo_from_ttm(tbo);
	struct nvgpu_ttm *ttm = nvgpu_ttm_from_bdev(tbo->bdev);
	struct ttm_resource *old_mem = tbo->resource;
	struct nvgsp_vram_alloc *vram_alloc;
	bool vram_to_sysmem;
	uint64_t size;
	uint64_t done;
	int error;

	if (old_mem->mem_type == TTM_PL_VRAM &&
	    new_mem->mem_type == TTM_PL_SYSTEM) {
		vram_to_sysmem = true;
		if (tbo->ttm == NULL)
			return (-ENXIO);
		vram_alloc = nvgpu_ttm_vram_alloc(old_mem);
	} else if (old_mem->mem_type == TTM_PL_SYSTEM &&
	    new_mem->mem_type == TTM_PL_VRAM) {
		vram_to_sysmem = false;
		if (tbo->ttm == NULL)
			return (-ENXIO);
		vram_alloc = nvgpu_ttm_vram_alloc(new_mem);
	} else {
		return (-EOPNOTSUPP);
	}

	error = ttm_bo_wait_ctx(tbo, ctx);
	if (error != 0)
		return (error);
	error = ttm_tt_populate(tbo->bdev, tbo->ttm, ctx);
	if (error != 0)
		return (error);

	size = new_mem->size;
	if (size > bo->tbo.base.size)
		size = bo->tbo.base.size;
	for (done = 0; done < size;) {
		uint64_t chunk = MIN(size - done, NVGPU_TTM_MOVE_BAR1_CHUNK_SIZE);
		uint64_t gva = 0;
		void *iomap;

		chunk = round_page(chunk);
		if (done + chunk > size)
			chunk = size - done;
		error = nvgsp_bar_map_vram_range(ttm->gpu,
		    nvgsp_vram_alloc_get_paddr(vram_alloc) + done, chunk, &gva);
		if (error != 0)
			return (error < 0 ? error : -error);
		iomap = ioremap_wc(rman_get_start(nvgpu_device_get_bar(ttm->gpu, 1)) +
		    gva, chunk);
		if (iomap == NULL) {
			nvgsp_bar_unmap_vram_range(ttm->gpu, gva, chunk);
			return (-ENOMEM);
		}

		for (uint64_t off = 0; off < chunk; off += PAGE_SIZE) {
			unsigned long page_index =
			    (unsigned long)((done + off) >> PAGE_SHIFT);
			unsigned long chunk_page = (unsigned long)(off >> PAGE_SHIFT);

			error = nvgpu_ttm_move_chunk_copy_page(tbo->ttm, iomap,
			    page_index, chunk_page, vram_to_sysmem);
			if (error != 0)
				break;
		}
		mb();
		iounmap(iomap);
		nvgsp_bar_unmap_vram_range(ttm->gpu, gva, chunk);
		if (error != 0)
			return (error);
		done += chunk;
	}

	ttm_bo_move_sync_cleanup(tbo, new_mem);
	return (0);
}

static int
nvgpu_ttm_bo_move(struct ttm_buffer_object *tbo, bool evict,
    struct ttm_operation_ctx *ctx, struct ttm_resource *new_mem,
    struct ttm_place *hop)
{
	struct nvgpu_bo *bo = nvgpu_bo_from_ttm(tbo);
	struct ttm_resource *old = tbo->resource;
	int error = 0;

	if (!old || (old->mem_type != TTM_PL_VRAM &&
	    new_mem->mem_type != TTM_PL_VRAM))
		ttm_bo_move_null(tbo, new_mem);
	else if (old->mem_type == TTM_PL_SYSTEM || new_mem->mem_type == TTM_PL_SYSTEM)
		error = nvgpu_ttm_move_chunked_bar1(tbo, ctx, new_mem);
	else
		error = ttm_bo_move_memcpy(tbo, ctx, new_mem);
	if (error == 0)
		nvgpu_bo_refresh_ttm_domain(bo, bo->preferred_domain);
	return (error);
}

static void
nvgpu_ttm_evict_flags(struct ttm_buffer_object *bo __unused,
    struct ttm_placement *placement)
{
	static const struct ttm_place system = {
		.fpfn = 0,
		.lpfn = 0,
		.mem_type = TTM_PL_SYSTEM,
	};

	placement->placement = &system;
	placement->num_placement = 1;
}

static int
nvgpu_ttm_io_mem_reserve(struct ttm_device *bdev, struct ttm_resource *mem)
{
	struct nvgpu_ttm *ttm = nvgpu_ttm_from_bdev(bdev);
	struct nvgsp_vram_alloc *alloc;
	uint32_t pages;
	int error;

	mem->bus.addr = NULL;
	mem->bus.offset = 0;
	mem->bus.is_iomem = false;
	switch (mem->mem_type) {
	case TTM_PL_SYSTEM:
	case TTM_PL_TT:
		return (0);
	case TTM_PL_VRAM:
		if (nvgpu_device_get_bar(ttm->gpu, 1) == NULL)
			return (-EINVAL);
		alloc = nvgpu_ttm_vram_alloc(mem);
		pages = (uint32_t)PFN_UP(mem->size);
		if (pages == 0 || (uint64_t)pages != PFN_UP(mem->size))
			return (-EINVAL);
		error = nvgsp_vram_alloc_map_bar1_scatter(ttm->gpu, alloc,
		    mem->size, pages);
		if (error != 0)
			return (error < 0 ? error : -error);
		mem->bus.offset = nvgsp_vram_alloc_bar1_gva(alloc, 0);
		mem->bus.caching = ttm_write_combined;
		mem->bus.offset += rman_get_start(nvgpu_device_get_bar(ttm->gpu, 1));
		mem->bus.is_iomem = true;
		return (0);
	default:
		return (-EINVAL);
	}
}

static void
nvgpu_ttm_io_mem_free(struct ttm_device *bdev, struct ttm_resource *mem)
{
	struct nvgpu_ttm *ttm = nvgpu_ttm_from_bdev(bdev);
	struct nvgsp_vram_alloc *alloc;

	if (mem->mem_type != TTM_PL_VRAM)
		return;
	alloc = nvgpu_ttm_vram_alloc(mem);
	nvgsp_vram_alloc_unmap_bar1_scatter(ttm->gpu, alloc);
}

static unsigned long
nvgpu_ttm_io_mem_pfn(struct ttm_buffer_object *tbo, unsigned long page_offset)
{
	struct nvgpu_bo *bo = nvgpu_bo_from_ttm(tbo);
	uint64_t gva;

	if (tbo->resource->mem_type != TTM_PL_VRAM ||
	    bo->tbo.base.dev == NULL || nvgpu_device_get_bar(bo->tbo.base.dev->dev_private, 1) == NULL)
		return (0);
	gva = nvgsp_vram_alloc_bar1_gva(nvgpu_ttm_vram_alloc(tbo->resource),
	    page_offset);
	if (gva == 0)
		return (0);
	return ((unsigned long)((rman_get_start(nvgpu_device_get_bar(
	    bo->tbo.base.dev->dev_private, 1)) + gva) >> PAGE_SHIFT));
}

static const struct ttm_device_funcs nvgpu_ttm_bo_driver = {
	.ttm_tt_create = nvgpu_ttm_tt_create,
	.ttm_tt_populate = nvgpu_ttm_tt_populate,
	.ttm_tt_unpopulate = nvgpu_ttm_tt_unpopulate,
	.ttm_tt_destroy = nvgpu_ttm_tt_destroy,
	.eviction_valuable = ttm_bo_eviction_valuable,
	.evict_flags = nvgpu_ttm_evict_flags,
	.move = nvgpu_ttm_bo_move,
	.io_mem_reserve = nvgpu_ttm_io_mem_reserve,
	.io_mem_free = nvgpu_ttm_io_mem_free,
	.io_mem_pfn = nvgpu_ttm_io_mem_pfn,
};

static void
nvgpu_ttm_fini_managers(struct nvgpu_ttm *ttm)
{
	if (ttm->tt_initialized)
		ttm_range_man_fini(&ttm->bdev, TTM_PL_TT);
	if (ttm->vram_initialized) {
		ttm_resource_manager_set_used(&ttm->vram, false);
		ttm_resource_manager_cleanup(&ttm->vram);
		ttm_set_driver_manager(&ttm->bdev, TTM_PL_VRAM, NULL);
	}
	ttm_device_fini(&ttm->bdev);
	kfree(ttm);
}

int
nvgpu_ttm_init(struct nvgpu_device *gpu, struct drm_device *ddev)
{
	struct nvgpu_ttm *ttm;
	uint64_t tt_size;
	uint64_t vram_size;
	int error;

	ttm = kzalloc(sizeof(*ttm), GFP_KERNEL);
	if (ttm == NULL)
		return (ENOMEM);
	ttm->gpu = gpu;

	error = ttm_device_init(&ttm->bdev, &nvgpu_ttm_bo_driver, ddev->dev,
	    NULL, ddev->vma_offset_manager, false, false);
	if (error != 0) {
		kfree(ttm);
		return (-error);
	}
	vram_size = nvgsp_state_get_fb_usable_size(gpu);
	if (vram_size != 0) {
		ttm->vram.func = &nvgpu_ttm_vram_manager_func;
		ttm_resource_manager_init(&ttm->vram, &ttm->bdev,
		    vram_size >> PAGE_SHIFT);
		ttm_set_driver_manager(&ttm->bdev, TTM_PL_VRAM, &ttm->vram);
		ttm_resource_manager_set_used(&ttm->vram, true);
		ttm->vram_initialized = true;
	}

	tt_size = vram_size;
	if (tt_size == 0)
		tt_size = 256ULL << 20;
	error = ttm_range_man_init(&ttm->bdev, TTM_PL_TT, true, tt_size >> PAGE_SHIFT);
	if (error != 0)
		goto fail_vram;
	ttm->tt_initialized = true;

	nvgpu_device_set_ttm(gpu, ttm);
	nvgpu_log(NVGPU_LOG_INFO,
	    "ttm initialized: vram=0x%llx tt=0x%llx\n",
	    (unsigned long long)vram_size, (unsigned long long)tt_size);
	return (0);

fail_vram:
	nvgpu_ttm_fini_managers(ttm);
	return (-error);
}

void
nvgpu_ttm_fini(struct nvgpu_device *gpu)
{
	struct nvgpu_ttm *ttm = nvgpu_device_get_ttm(gpu);

	if (ttm == NULL)
		return;
	nvgpu_device_set_ttm(gpu, NULL);
	nvgpu_ttm_fini_managers(ttm);
}

struct ttm_device *
nvgpu_ttm_get_bo_device(struct nvgpu_device *gpu)
{
	struct nvgpu_ttm *ttm = nvgpu_device_get_ttm(gpu);

	return (ttm != NULL ? &ttm->bdev : NULL);
}

/* DragonFly calls the constructor once per shared pager object. */
static int
nvgpu_ttm_pager_hold(void *handle, vm_ooffset_t size, vm_prot_t prot,
    vm_ooffset_t foff, struct ucred *cred, u_short *color)
{
	struct drm_gem_object *gem = handle;
	struct nvgpu_device *gpu = gem->dev->dev_private;
	int error;

	error = nvgpu_unload_hold_by_mmap(gpu);
	if (error)
		return (error);
	error = drm_gem_pager_ctor(handle, size, prot, foff, cred, color);
	if (error)
		nvgpu_unload_release_by_mmap(gpu);
	return (error);
}

static void
nvgpu_ttm_pager_release(void *handle)
{
	struct drm_gem_object *gem = handle;
	struct nvgpu_device *gpu = gem->dev->dev_private;

	ttm_bo_vm_ops.cdev_pg_dtor(handle);
	nvgpu_unload_release_by_mmap(gpu);
}

static int
nvgpu_ttm_pager_fault(vm_object_t vm_obj, vm_ooffset_t offset, int prot,
    vm_page_t *mres)
{
	return (ttm_bo_vm_ops.cdev_pg_fault(vm_obj, offset, prot, mres));
}

const struct cdev_pager_ops nvgpu_ttm_pager_ops = {
	.cdev_pg_ctor = nvgpu_ttm_pager_hold,
	.cdev_pg_dtor = nvgpu_ttm_pager_release,
	.cdev_pg_fault = nvgpu_ttm_pager_fault,
};
