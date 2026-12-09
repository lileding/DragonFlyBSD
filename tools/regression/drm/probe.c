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
#include <linux/slab.h>
#include <linux/interrupt.h>
#include <linux/llist.h>
#include <linux/wait_bit.h>
#include <linux/xarray.h>
#include <linux/idr.h>
#include <linux/bitmap.h>
#include <linux/timekeeping.h>
#include <asm/cmpxchg.h>
#include <linux/iosys-map.h>
#include "i915/gt/shmem_utils.h"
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
struct tasklet_probe {
	struct tasklet_struct work;
	atomic_t calls;
};

static void
probe_tasklet(struct tasklet_struct *work)
{
	struct tasklet_probe *p = from_tasklet(p, work, work);

	if (atomic_inc_return(&p->calls) == 1)
		tasklet_hi_schedule(work);
}

static void
probe_legacy_tasklet(unsigned long data)
{
	atomic_inc((atomic_t *)data);
}

static int
probe_schedule(void)
{
	struct tasklet_probe p;
	struct llist_head head;
	struct entry {
		int value;
		struct llist_node link;
	} a = { .value = 1 }, b = { .value = 2 }, *pos, *next;
	int sum = 0, old = 1, i;

	init_llist_head(&head);
	a.link.next = &b.link;
	CHECK(llist_add_batch(&a.link, &b.link, &head));
	llist_for_each_entry_safe(pos, next, llist_del_all(&head), link)
		sum += pos->value;
	CHECK(sum == 3 && llist_empty(&head));
	CHECK(!try_cmpxchg(&sum, &old, 4) && old == 3 && sum == 3);
	CHECK(try_cmpxchg(&sum, &old, 4) && sum == 4);

	atomic_set(&p.calls, 0);
	tasklet_setup(&p.work, probe_tasklet);
	tasklet_disable(&p.work);
	tasklet_schedule(&p.work);
	tasklet_schedule(&p.work);
	CHECK(atomic_read(&p.calls) == 0);
	tasklet_enable(&p.work);
	for (i = 0; i < hz && atomic_read(&p.calls) < 2; i++)
		tsleep(&p, 0, "tktest", 1);
	tasklet_kill(&p.work);
	CHECK(atomic_read(&p.calls) == 2);
	tasklet_init(&p.work, probe_legacy_tasklet, (unsigned long)&p.calls);
	tasklet_hi_schedule(&p.work);
	tasklet_kill(&p.work);
	CHECK(atomic_read(&p.calls) == 3);
	tasklet_disable(&p.work);
	tasklet_hi_schedule(&p.work);
	tasklet_kill(&p.work);
	tasklet_enable(&p.work);
	CHECK(atomic_read(&p.calls) == 3 && p.work.state == 0);
	kprintf("TASKLET PASS coalescing, requeue, drain, llist and compare-exchange\n");
	return 0;
}

struct gt_probe {
	struct irq_work irq;
	unsigned long bits;
};

static void
probe_gt_signal(struct irq_work *irq)
{
	struct gt_probe *p = container_of(irq, struct gt_probe, irq);

	tsleep(p, 0, "gtprobe", 2);
	clear_and_wake_up_bit(1, &p->bits);
}

static int
probe_gt(void)
{
	struct gt_probe p = { .bits = 3 };
	struct dma_fence a = {}, b = {}, *f;
	struct dma_fence *pending[] = { &a, &b }, *old[] = { &b, NULL };
	struct dma_fence **active = old;
	struct dma_fence_array array = {
		.base.ops = &dma_fence_array_ops, .num_fences = 2, .fences = pending
	};
	unsigned int i;
	int ret;

	CHECK(xchg(&active, pending) == old && active == pending);
	dma_fence_array_for_each(f, i, &array.base)
		CHECK(i < 2 && f == pending[i]);
	CHECK(i == 2);
	dma_fence_array_for_each(f, i, &a)
		CHECK(i == 0 && f == &a);
	CHECK(i == 1);
	array.num_fences = 0;
	CHECK(dma_fence_array_first(&array.base) == NULL);
	CHECK(wait_on_bit_timeout(&p.bits, 0, TASK_UNINTERRUPTIBLE, 2) != 0);
	init_irq_work(&p.irq, probe_gt_signal);
	irq_work_queue(&p.irq);
	ret = wait_on_bit_timeout(&p.bits, 1, TASK_UNINTERRUPTIBLE, hz);
	irq_work_sync(&p.irq);
	CHECK(!ret && p.bits == 1);
	CHECK(wait_on_bit(&p.bits, 1, TASK_UNINTERRUPTIBLE) == 0);
	kprintf("GT PASS port exchange, fence iteration, bit timeout and IRQ work wakeup\n");
	return 0;
}

static int
probe_guc(void)
{
	struct xarray xa;
	struct ida ids = {};
	unsigned int a, b, next = 2, count = 0;
	unsigned long index, mask[2], expected[2] = { 0, 1 };
	u32 fuse[] = { 1, 0, ~0U };
	void *item;
	wait_queue_head_t q;
	DEFINE_WAIT_FUNC(wait, woken_wake_function);
	bool valid;

	xa_init_flags(&xa, XA_FLAGS_LOCK_IRQ);
	CHECK(xa_alloc_cyclic_irq(&xa, &a, &a, 2, &next, GFP_KERNEL) == 0);
	CHECK(a == 2 && next == 0);
	CHECK(xa_alloc_cyclic_irq(&xa, &b, &b, 2, &next, GFP_ATOMIC) == 0);
	CHECK(b == 0 && next == 1);
	xa_lock_irq(&xa);
	valid = xa_load(&xa, a) == &a;
	xa_for_each(&xa, index, item) {
		valid &= (index == a && item == &a) || (index == b && item == &b);
		count++;
	}
	xa_unlock_irq(&xa);
	CHECK(valid && count == 2);
	CHECK(xa_erase_irq(&xa, a) == &a && xa_erase_irq(&xa, b) == &b);
	xa_destroy(&xa);

	/* i915 registers a default context, then reserves IDs for lazy creation. */
	xa_init_flags(&xa, XA_FLAGS_ALLOC1);
	CHECK(xa_store(&xa, 0, &xa, GFP_KERNEL) == NULL);
	CHECK(xa_alloc(&xa, &a, NULL, 2, GFP_KERNEL) == 0 && a == 1);
	CHECK(xa_alloc(&xa, &b, NULL, 2, GFP_KERNEL) == 0 && b == 2);
	CHECK(xa_alloc(&xa, &next, NULL, 2, GFP_KERNEL) == -EBUSY);
	CHECK(xa_load(&xa, a) == NULL && xa_load(&xa, b) == NULL);
	CHECK(xa_store(&xa, b, &b, GFP_KERNEL) == NULL);
	count = 0;
	xa_for_each(&xa, index, item) {
		CHECK((index == 0 && item == &xa) || (index == b && item == &b));
		count++;
	}
	CHECK(count == 2);
	CHECK(xa_erase(&xa, a) == NULL);
	CHECK(xa_alloc(&xa, &next, NULL, 2, GFP_KERNEL) == 0 && next == a);
	CHECK(xa_store(&xa, a, &a, GFP_KERNEL) == NULL);
	CHECK(xa_load(&xa, a) == &a && xa_erase(&xa, a) == &a);
	CHECK(xa_store(&xa, b, NULL, GFP_KERNEL) == &b);
	CHECK(xa_erase(&xa, 0) == &xa && xa_empty(&xa));
	xa_destroy(&xa);
	kprintf("CTXID PASS deferred context reservation, iteration and reuse\n");

	ida_init(&ids);
	CHECK(ida_alloc_range(&ids, 4, 5, GFP_KERNEL) == 4);
	CHECK(ida_alloc_range(&ids, 4, 5, GFP_KERNEL) == 5);
	CHECK(ida_alloc_range(&ids, 4, 5, GFP_KERNEL) == -ENOSPC);
	ida_free(&ids, 4);
	CHECK(ida_alloc_range(&ids, 4, 4, GFP_KERNEL) == 4);
	ida_free(&ids, 5);
	ida_free(&ids, 4);
	ida_destroy(&ids);

	bitmap_from_arr32(mask, fuse, 65);
	CHECK(mask[0] == 1 && mask[1] == 1);
	CHECK(!bitmap_intersects(mask, expected, 64));
	CHECK(bitmap_intersects(mask, expected, 65));
	bitmap_shift_right(mask, mask, 1, 65);
	CHECK(mask[0] == BIT_ULL(63) && !mask[1]);
	bitmap_shift_right(mask, mask, 64, 65);
	CHECK(!mask[0] && !mask[1]);

	init_waitqueue_head(&q);
	add_wait_queue(&q, &wait);
	/* A firmware reply may arrive before the sender goes to sleep. */
	wake_up(&q);
	remove_wait_queue(&q, &wait);
	CHECK(wait.flags & WQ_FLAG_WOKEN);
	lockuninit(&q.lock);
	CHECK(ms_to_ktime(1500) == 1500000000 && ktime_get_boottime_ns() > 0);
	kprintf("GUC PASS cyclic IDs, locked lookup, ID ranges, topology and early wakeup\n");
	return 0;
}

static unsigned int ctor_calls;

static void
probe_ctor(void *ptr)
{
	*(u32 *)ptr = 0xdeadbeef;
	ctor_calls++;
}

static int
probe_i915_vm(void)
{
	const unsigned int count = SG_MAX_SINGLE_ALLOC + 1;
	const char data[] = "cross-page";
	char out[sizeof(data) + 2] = {0};
	struct iosys_map map;
	struct kmem_cache *cache;
	struct sg_table st;
	struct scatterlist *sg;
	unsigned long pfns[2] = {};
	void *wc;
	vm_object_t vm;
	u32 *ptr;
	unsigned int i;

	cache = kmem_cache_create("drm-test", sizeof(u32), __alignof__(u32),
	    SLAB_HWCACHE_ALIGN | SLAB_RECLAIM_ACCOUNT | SLAB_TYPESAFE_BY_RCU,
	    probe_ctor);
	CHECK(cache != NULL);
	ptr = kmem_cache_alloc(cache, GFP_KERNEL);
	CHECK(ptr && *ptr == 0xdeadbeef && ctor_calls == 1);
	kmem_cache_free(cache, ptr);
	ptr = kmem_cache_zalloc(cache, GFP_KERNEL);
	CHECK(ptr && *ptr == 0xdeadbeef && ctor_calls == 2);
	kmem_cache_free(cache, ptr);
	kmem_cache_destroy(cache);
	kprintf("SLAB PASS constructor on alloc and zalloc\n");

	vm = vm_object_allocate(OBJT_DEFAULT, count);
	CHECK(i915_vm_reference(vm, VM_MEMATTR_WRITE_COMBINING) == vm);
	CHECK(i915_vm_reference(vm, VM_MEMATTR_DEFAULT) == NULL);
	CHECK(i915_vm_reference(vm, VM_MEMATTR_WRITE_COMBINING) == vm);
	vm_object_deallocate(vm);
	vm_object_deallocate(vm);
	CHECK(i915_vm_reference(vm, VM_MEMATTR_DEFAULT) == vm);
	vm_object_deallocate(vm);
	CHECK(vm->ref_count == 1 && vm->memattr == VM_MEMATTR_DEFAULT);
	CHECK(uao_write(vm, PAGE_SIZE - 3, data, sizeof(data)) == 0);
	CHECK(uao_read(vm, PAGE_SIZE - 3, out, sizeof(data)) == 0);
	CHECK(memcmp(data, out, sizeof(data)) == 0);
	memset(out, 0, sizeof(out));
	iosys_map_set_vaddr(&map, out);
	CHECK(uao_read_to_iosys_map(vm, PAGE_SIZE - 3, &map, 1, sizeof(data)) == 0);
	CHECK(!out[0] && !out[sizeof(out) - 1] && !memcmp(data, out + 1, sizeof(data)));
	CHECK(uao_read(vm, -1, out, 1) == -EINVAL);
	CHECK(uao_write(vm, ptoa(count) - 1, data, 2) == -EINVAL);
	CHECK(uao_read_to_iosys_map(vm, 0, &map, SIZE_MAX, 1) == -EINVAL);
	CHECK(i915_vm_pin_pages(vm, PAGE_SIZE + 1, &st) == -EINVAL);
	CHECK(i915_vm_pin_pages(vm, ptoa(count), &st) == 0);
	CHECK(st.orig_nents == count);
	for_each_sg(st.sgl, sg, st.orig_nents, i) {
		vm_page_t m = (vm_page_t)sg_page(sg);
		CHECK(m->object == vm && m->pindex == i && m->wire_count == 1);
		if (i == count - 1)
			pfns[0] = page_to_pfn(sg_page(sg));
	}
	CHECK(i == count);
	/* Check a non-contiguous device mapping without touching a WB alias. */
	pfns[1] = page_to_pfn(sg_page(st.sgl));
	CHECK(i915_vm_map_wc(pfns, 0) == NULL);
	wc = i915_vm_map_wc(pfns, 2);
	CHECK(wc != NULL && vtophys(wc) == ptoa(pfns[0]));
	CHECK(vtophys((char *)wc + PAGE_SIZE) == ptoa(pfns[1]));
	i915_vm_unmap_wc(wc, 2);
	i915_vm_unpin_pages(&st, count, true, true);
	vm_object_deallocate(vm);
	kprintf("I915VM PASS cross-page copy, bounds, chained SG and WC mapping\n");
	return 0;
}

int probe_i915_pm(void);
int probe_i915_global(void);

static int
probe_event(module_t mod, int type, void *arg)
{
	int i;
	struct drm_gem_dma_object *dma;
	vm_object_t vm;
	struct page *pg;
	if (type != MOD_LOAD)
		return 0;
	CHECK(probe_schedule() == 0);
	CHECK(probe_gt() == 0);
	CHECK(probe_guc() == 0);
	CHECK(probe_i915_pm() == 0);
	CHECK(probe_i915_global() == 0);
	CHECK(probe_i915_vm() == 0);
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
