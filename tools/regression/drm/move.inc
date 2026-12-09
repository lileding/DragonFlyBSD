#include <drm/ttm/ttm_range_manager.h>
#include <drm/ttm/ttm_placement.h>
#include <linux/iosys-map.h>
#include <linux/slab.h>
static struct drm_driver drv = {.driver_features = DRIVER_GEM};
static struct drm_device dev = {
    .dev = &hw, .driver = &drv, .driver_features = DRIVER_GEM};
static unsigned vram[4 * PAGE_SIZE / sizeof(unsigned)];
static int destroyed, creates, releases, reserves, frees;
static struct ttm_tt *
create_tt(struct ttm_buffer_object *obj, u32 flags)
{
	struct ttm_tt *tt = kzalloc(sizeof(*tt), GFP_KERNEL);
	if (!tt || ttm_tt_init(tt, obj, flags, ttm_cached, 0))
		return NULL;
	creates++;
	return tt;
}
static void
destroy_tt(struct ttm_device *d, struct ttm_tt *tt)
{
	ttm_tt_fini(tt);
	kfree(tt);
	releases++;
}
static void
destroy_bo(struct ttm_buffer_object *obj)
{
	destroyed++;
	drm_gem_object_release(&obj->base);
}
static int
mock_move(struct ttm_buffer_object *obj, bool evict, struct ttm_operation_ctx *ctx,
    struct ttm_resource *mem, struct ttm_place *hop)
{
	if (!obj->resource) {
		ttm_bo_move_null(obj, mem);
		return 0;
	}
	return ttm_bo_move_memcpy(obj, ctx, mem);
}
static int inject;
static int
reserve_io(struct ttm_device *d, struct ttm_resource *mem)
{
	if (mem->mem_type == TTM_PL_VRAM) {
		if (inject)
			return -EIO;
		mem->bus.addr = vram;
		mem->bus.is_iomem = true;
		reserves++;
	}
	return 0;
}
static void
free_io(struct ttm_device *d, struct ttm_resource *mem)
{
	frees++;
}
static void
evict_flags(struct ttm_buffer_object *obj, struct ttm_placement *pl)
{
	static const struct ttm_place place = {.mem_type = TTM_PL_SYSTEM};
	pl->num_placement = 1;
	pl->placement = &place;
}
static const struct ttm_device_funcs mops = {.evict_flags = evict_flags,
    .eviction_valuable = ttm_bo_eviction_valuable,
    .ttm_tt_create = create_tt,
    .ttm_tt_destroy = destroy_tt,
    .move = mock_move,
    .io_mem_reserve = reserve_io,
    .io_mem_free = free_io};
static int
testmove(void)
{
	struct ttm_operation_ctx ctx = {0};
	struct ttm_place place = {.mem_type = TTM_PL_SYSTEM};
	struct ttm_placement pl = {.num_placement = 1, .placement = &place};
	struct iosys_map m = {0};
	struct ttm_bo_kmap_obj k = {0};
	unsigned *p;
	int i, r;
	kprintf("MOVE begin\n");
	memset(&bo, 0, sizeof(bo));
	memset(&bdev, 0, sizeof(bdev));
	drm_vma_offset_manager_init(
	    &mgr, DRM_FILE_PAGE_OFFSET_START, DRM_FILE_PAGE_OFFSET_SIZE);
	dev.vma_offset_manager = &mgr;
	kref_init(&dev.ref);
	CHECK(ttm_device_init(&bdev, &mops, &hw, NULL, &mgr, false, false) == 0);
	CHECK(ttm_range_man_init(&bdev, TTM_PL_VRAM, false, 16) == 0);
	drm_gem_private_object_init(&dev, &bo.base, sizeof(vram));
	CHECK(ttm_bo_init_reserved(&bdev, &bo, ttm_bo_type_device, &pl, 1, &ctx, NULL,
	          NULL, destroy_bo) == 0);
	kprintf("MOVE initialized\n");
	for (r = 0; r < 8; r++) {
		CHECK(ttm_bo_vmap(&bo, &m) == 0 && !m.is_iomem);
		p = m.vaddr;
		for (i = 0; i < ARRAY_SIZE(vram); i++) {
			CHECK(p[i] == (r ? (0xabc00000 + i + r - 1) : 0));
			p[i] = 0x12340000 + i + r;
		}
		ttm_bo_vunmap(&bo, &m);
		CHECK(ttm_bo_kmap(&bo, 1, 2, &k) == 0);
		CHECK(((unsigned *)k.virtual)[0] == 0x12340000 + PAGE_SIZE / 4 + r);
		ttm_bo_kunmap(&k);
		place.mem_type = TTM_PL_VRAM;
		if (r == 0) {
			static unsigned other[ARRAY_SIZE(vram)];
			struct ttm_resource a = {.size = sizeof(vram),
			    .bus = {.addr = vram, .is_iomem = true}};
			struct ttm_resource b = {.size = sizeof(other),
			    .bus = {.addr = other, .is_iomem = true}};
			struct ttm_kmap_iter_linear_io x, y;
			struct ttm_kmap_iter_tt t;
			struct ttm_kmap_iter *it = ttm_kmap_iter_tt_init(&t, bo.ttm);
			CHECK(!IS_ERR(ttm_kmap_iter_linear_io_init(&x, &bdev, &a)));
			CHECK(!IS_ERR(ttm_kmap_iter_linear_io_init(&y, &bdev, &b)));
			iosys_map_set_vaddr_iomem(&x.dmap, vram);
			iosys_map_set_vaddr_iomem(&y.dmap, other);
			ttm_move_memcpy(false, 4, &x.base, it, bdev.memt);
			ttm_move_memcpy(false, 4, &y.base, &x.base, bdev.memt);
			ttm_move_memcpy(true, 4, &x.base, it, bdev.memt);
			for (i = 0; i < ARRAY_SIZE(vram); i++)
				CHECK(!vram[i] && other[i] == 0x12340000 + i);
			ttm_move_memcpy(false, 4, it, &x.base, bdev.memt);
			CHECK(!*(unsigned *)page_address(bo.ttm->pages[0]));
			ttm_move_memcpy(false, 4, it, &y.base, bdev.memt);
			a.bus.addr = b.bus.addr = NULL;
			ttm_kmap_iter_linear_io_fini(&x, &bdev, &a);
			ttm_kmap_iter_linear_io_fini(&y, &bdev, &b);
			kprintf("MOVE PASS TT/IO, IO/IO, clear, IO/TT\n");
			inject = 1;
			CHECK(ttm_bo_validate(&bo, &pl, &ctx) == -EIO);
			inject = 0;
			CHECK(bo.resource->mem_type == TTM_PL_SYSTEM &&
			      !ttm_resource_manager_usage(
			          ttm_manager_type(&bdev, TTM_PL_VRAM)));
			CHECK(ttm_bo_vmap(&bo, &m) == 0 &&
			      !memcmp(m.vaddr, other, sizeof(other)));
			ttm_bo_vunmap(&bo, &m);
			kprintf("MOVE PASS reservation failure rollback\n");
		}
		CHECK(ttm_bo_validate(&bo, &pl, &ctx) == 0 &&
		      bo.resource->mem_type == TTM_PL_VRAM);
		CHECK(ttm_bo_vmap(&bo, &m) == 0 && m.is_iomem);
		CHECK(m.vaddr_iomem == vram);
		for (i = 0; i < ARRAY_SIZE(vram); i++) {
			CHECK(vram[i] == 0x12340000 + i + r);
			vram[i] = 0xabc00000 + i + r;
		}
		ttm_bo_vunmap(&bo, &m);
		place.mem_type = TTM_PL_SYSTEM;
		if (r & 1) {
			ttm_bo_unreserve(&bo);
			CHECK(ttm_resource_manager_evict_all(
			          &bdev, ttm_manager_type(&bdev, TTM_PL_VRAM)) == 0);
			CHECK(ttm_bo_reserve(&bo, false, false, NULL) == 0);
			CHECK(bo.resource->mem_type == TTM_PL_SYSTEM);
		} else
			CHECK(ttm_bo_validate(&bo, &pl, &ctx) == 0 &&
			      bo.resource->mem_type == TTM_PL_SYSTEM);
		CHECK(ttm_bo_vmap(&bo, &m) == 0 && !m.is_iomem);
		p = m.vaddr;
		for (i = 0; i < ARRAY_SIZE(vram); i++)
			CHECK(p[i] == 0xabc00000 + i + r);
		ttm_bo_vunmap(&bo, &m);
	}
	ttm_bo_unreserve(&bo);
	ttm_bo_put(&bo);
	flush_workqueue(bdev.wq);
	kprintf("MOVE destroyed=%d TT=%d/%d IO=%d/%d\n", destroyed, creates, releases,
	    reserves, frees);
	CHECK(destroyed == 1 && creates == releases && reserves == frees);
	CHECK(!ttm_resource_manager_usage(&bdev.sysman));
	CHECK(!ttm_resource_manager_usage(ttm_manager_type(&bdev, TTM_PL_VRAM)));
	CHECK(ttm_range_man_fini(&bdev, TTM_PL_VRAM) == 0);
	ttm_device_fini(&bdev);
	drm_vma_offset_manager_destroy(&mgr);
	kprintf("MOVE PASS 8 system/VRAM roundtrips incl 4 evictions, vmap, partial "
	        "kmap, accounting\n");
	return 0;
}
