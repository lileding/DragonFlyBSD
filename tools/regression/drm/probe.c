#include <linux/anon_inodes.h>
#include <linux/dma-fence-unwrap.h>
#include <linux/eventfd.h>
#include <linux/export.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/sched/signal.h>
#include <linux/sync_file.h>
#include <linux/uaccess.h>

#include <drm/drm.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_print.h>
#include <drm/drm_syncobj.h>
#include <linux/dma-fence-array.h>
#include <drm/drm_utils.h>

#include "drm_internal.h"
#include <sys/kern_syscall.h>
#include <linux/dma-buf.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_prime.h>
#include <sys/conf.h>
#include <sys/device.h>
#include <vm/vm_pager.h>
#include <linux/shmem_fs.h>
#include <drm/ttm/ttm_bo.h>
#include <drm/ttm/ttm_tt.h>
#define CHECK(x)                                                                       \
	do {                                                                           \
		if (!(x)) {                                                            \
			kprintf("VM FAIL line %d: %s\n", __LINE__, #x);                \
			return EINVAL;                                                 \
		}                                                                      \
	} while (0)
static struct drm_driver drv = {.driver_features = DRIVER_GEM};
static struct device hw;
static struct drm_device dev = {
    .dev = &hw, .driver = &drv, .driver_features = DRIVER_GEM};
static struct drm_minor node = {.dev = &dev};
static struct drm_file file[2];
static struct drm_vma_offset_manager mgr;
static struct ttm_device_funcs funcs;
static struct ttm_device bdev = {.funcs = &funcs};
static struct ttm_buffer_object bo;
static struct ttm_resource res;
static struct ttm_tt tt;
static struct drm_gem_object mem;
static struct drm_gem_object *gem[3];
static u32 handles[3];
static u64 offsets[3];
static int freed;
static void
release_mem(struct drm_gem_object *g)
{
	drm_gem_object_release(g);
	freed++;
}
static void
release_bo(struct drm_gem_object *g)
{
	drm_gem_put_pages(&mem, (struct vm_page **)tt.pages, true, true);
	drm_gem_object_release(g);
	drm_gem_object_put(&mem);
	freed++;
}
static const struct drm_gem_object_funcs memops = {.free = release_mem};
static const struct drm_gem_object_funcs boops = {
    .free = release_bo, .vm_ops = &ttm_bo_vm_ops};
static int
op(struct dev_open_args *ap)
{
	(*ap->a_fpp)->private_data = &file[minor(ap->a_head.a_dev)];
	return 0;
}
static int
io(struct dev_ioctl_args *ap)
{
	int i;
	if (ap->a_cmd == _IOR('Z', 1, u64[3])) {
		memcpy(ap->a_data, offsets, sizeof(offsets));
		return 0;
	}
	if (ap->a_cmd == _IO('Z', 2)) {
		for (i = 0; i < 3; ++i)
			CHECK(drm_gem_handle_delete(&file[0], handles[i]) == 0);
		CHECK(kref_read(&dev.ref) == 3);
		return 0;
	}
	if (ap->a_cmd == _IO('Z', 3)) {
		kprintf("VM final dev refs=%d freed=%d\n", kref_read(&dev.ref), freed);
		CHECK(kref_read(&dev.ref) == 1 && freed == 2);
		return 0;
	}
	return ENOTTY;
}
static struct dev_ops ops = {
    {"gemtest", 0, D_TRACKCLOSE | D_MPSAFE}, .d_open = op, .d_ioctl = io};
static int
probe_event(module_t mod, int type, void *arg)
{
	int i;
	struct drm_gem_dma_object *dma;
	vm_object_t vm;
	struct page *pg;
	if (type != MOD_LOAD)
		return 0;
	kref_init(&dev.ref);
	dev.primary = &node;
	lockinit(&dev.object_name_lock, "test", 0, 0);
	dev.vma_offset_manager = &mgr;
	drm_vma_offset_manager_init(
	    &mgr, DRM_FILE_PAGE_OFFSET_START, DRM_FILE_PAGE_OFFSET_SIZE);
	for (i = 0; i < 2; ++i) {
		file[i].minor = &node;
		drm_gem_open(&dev, &file[i]);
		drm_prime_init_file_private(&file[i].prime);
	}
	mem.funcs = &memops;
	CHECK(drm_gem_object_init(&dev, &mem, 2 * PAGE_SIZE) == 0);
	gem[0] = &mem;
	dma = drm_gem_dma_create(&dev, 2 * PAGE_SIZE);
	CHECK(dma != NULL);
	gem[1] = &dma->base;
	bo.base.funcs = &boops;
	drm_gem_private_object_init(&dev, &bo.base, 2 * PAGE_SIZE);
	gem[2] = &bo.base;
	drm_gem_object_get(&mem);
	tt.pages = (struct page **)drm_gem_get_pages(&mem);
	CHECK(!IS_ERR_OR_NULL(tt.pages));
	tt.num_pages = 2;
	tt.caching = ttm_cached;
	tt.page_flags = TTM_TT_FLAG_PRIV_POPULATED;
	bo.ttm = &tt;
	bo.bdev = &bdev;
	bo.resource = &res;
	res.bo = &bo;
	bdev.man_drv[0] = &bdev.sysman;
	bdev.sysman.use_tt = true;
	lockinit(&bdev.lru_lock, "lrutest", 0, 0);
	INIT_LIST_HEAD(&bdev.sysman.lru[0]);
	INIT_LIST_HEAD(&res.lru.link);
	INIT_LIST_HEAD(&bdev.unevictable);
	vm = drm_gem_object_mmap(&bo.base, VM_PROT_READ, 0, PAGE_SIZE);
	CHECK(vm != NULL);
	tt.page_flags |= TTM_TT_FLAG_EXTERNAL;
	int holds = vm->hold_count;
	for (i = 0; i < 64; i++) {
		pg = shmem_read_mapping_page(vm, 0);
		CHECK(IS_ERR(pg) && vm->hold_count == holds);
	}
	tt.page_flags &= ~TTM_TT_FLAG_EXTERNAL;
	pg = shmem_read_mapping_page(vm, 0);
	CHECK(pg == tt.pages[0] && vm->hold_count == holds);
	put_page(pg);
	vm_object_deallocate(vm);
	CHECK(kref_read(&dev.ref) == 1);
	kprintf("VM PASS 64 denied external faults, balanced holds, retry, pager "
	        "release\n");
	for (i = 0; i < 3; ++i) {
		CHECK(drm_gem_handle_create(&file[0], gem[i], &handles[i]) == 0);
		CHECK(drm_gem_dumb_map_offset(
		          &file[0], &dev, handles[i], &offsets[i]) == 0);
		drm_gem_object_put(gem[i]);
	}
	ops.d_mmap_single = drm_cdevsw.d_mmap_single;
	for (i = 0; i < 2; ++i)
		CHECK(make_dev(&ops, i, 0, 0, 0600, "gemtest%d", i) != NULL);
	return 0;
}
static moduledata_t probe = {"drm_probe", probe_event, NULL};
DECLARE_MODULE(drm_probe, probe, SI_SUB_DRIVERS, SI_ORDER_MIDDLE);
