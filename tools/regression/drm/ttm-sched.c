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
#include <drm/gpu_scheduler.h>
#include <drm/ttm/ttm_device.h>
#include <linux/workqueue.h>
#define CHECK(x)                                                                       \
	do {                                                                           \
		if (!(x)) {                                                            \
			kprintf("TS FAIL line %d: %s\n", __LINE__, #x);                \
			return EINVAL;                                                 \
		}                                                                      \
	} while (0)
static struct device hw;
static struct drm_gpu_scheduler sched;
static struct drm_sched_entity ent;
static struct drm_sched_job jobs[16];
static struct lock lk = LOCK_INITIALIZER("test", 0, 0);
static const struct dma_fence_ops fops;
static struct dma_fence gate, done;
static atomic_t ran, freed;
static struct dma_fence *
run(struct drm_sched_job *job)
{
	atomic_inc(&ran);
	if (job == &jobs[0])
		return dma_fence_get(&done);
	if (job == &jobs[1])
		return ERR_PTR(-EIO);
	if (job == &jobs[2])
		return dma_fence_get_stub();
	return NULL;
}
static void
cleanup(struct drm_sched_job *job)
{
	drm_sched_job_cleanup(job);
	atomic_inc(&freed);
}
static const struct drm_sched_backend_ops backend = {
    .run_job = run, .free_job = cleanup};
static atomic_t started, allow, fired;
static struct work_struct blocker;
static void
block_work(struct work_struct *w)
{
	atomic_set(&started, 1);
	for (int i = 0; i < 5 * hz && !atomic_read(&allow); i++)
		tsleep(&allow, 0, "block", 1);
}
static void
timeout_work(struct work_struct *w)
{
	atomic_inc(&fired);
}
static int
testsched(void)
{
	struct drm_gpu_scheduler *list[] = {&sched};
	struct drm_sched_init_args args = {.ops = &backend,
	    .credit_limit = 1,
	    .num_rqs = DRM_SCHED_PRIORITY_COUNT,
	    .timeout = MAX_SCHEDULE_TIMEOUT,
	    .name = "schedtest",
	    .dev = &hw};
	struct dma_fence *f[16];
	int i;
	kprintf("SCHED begin\n");
	dma_fence_init(&gate, &fops, &lk, dma_fence_context_alloc(1), 1);
	dma_fence_init(&done, &fops, &lk, dma_fence_context_alloc(1), 1);
	CHECK(drm_sched_init(&sched, &args) == 0);
	CHECK(
	    drm_sched_entity_init(&ent, DRM_SCHED_PRIORITY_NORMAL, list, 1, NULL) == 0);
	for (i = 0; i < 16; i++) {
		CHECK(drm_sched_job_init(&jobs[i], &ent, 1, NULL, 0) == 0);
		if (!i)
			CHECK(drm_sched_job_add_dependency(
			          &jobs[i], dma_fence_get(&gate)) == 0);
		drm_sched_job_arm(&jobs[i]);
		f[i] = dma_fence_get(&jobs[i].s_fence->finished);
		drm_sched_entity_push_job(&jobs[i]);
	}
	flush_workqueue(sched.submit_wq);
	CHECK(!atomic_read(&ran));
	kprintf("SCHED dependency queued\n");
	dma_fence_signal(&gate);
	flush_workqueue(sched.submit_wq);
	CHECK(atomic_read(&ran) == 1 && !dma_fence_is_signaled(f[0]));
	CHECK(atomic_read(&sched.credit_count) == 1);
	dma_fence_signal(&done);
	for (i = 0; i < 16; i++) {
		CHECK(dma_fence_wait_timeout(f[i], false, 2 * hz) > 0);
		CHECK(f[i]->error == (i == 1 ? -EIO : 0));
		dma_fence_put(f[i]);
	}
	flush_workqueue(sched.submit_wq);
	kprintf("SCHED ran=%d freed=%d credits=%d\n", atomic_read(&ran),
	    atomic_read(&freed), atomic_read(&sched.credit_count));
	CHECK(atomic_read(&ran) == 16 && atomic_read(&freed) == 16 &&
	      atomic_read(&sched.credit_count) == 0);
	drm_sched_entity_destroy(&ent);
	INIT_WORK(&blocker, block_work);
	CHECK(queue_work(system_unbound_wq, &blocker));
	for (i = 0; i < hz && !atomic_read(&started); i++)
		tsleep(&started, 0, "start", 1);
	CHECK(atomic_read(&started));
	sched.work_tdr.work.func = timeout_work;
	CHECK(queue_delayed_work(system_unbound_wq, &sched.work_tdr, 0));
	CHECK(work_pending(&sched.work_tdr.work));
	drm_sched_fini(&sched);
	atomic_set(&allow, 1);
	wakeup(&allow);
	flush_workqueue(system_unbound_wq);
	CHECK(!atomic_read(&fired));
	kprintf("SCHED PASS queued timeout cancelled\n");
	CHECK(kref_read(&gate.refcount) == 1 && kref_read(&done.refcount) == 1);
	kprintf(
	    "SCHED PASS dependencies, credits, async completion, errors, cleanup\n");
	return 0;
}
static struct ttm_device bdev;
static const struct ttm_device_funcs funcs;
static struct drm_vma_offset_manager mgr;
static struct ttm_buffer_object bo;
static int
testtt(int mode)
{
	struct ttm_operation_ctx ctx = {0};
	struct ttm_tt tt = {0};
	int i, r;
	kprintf("TTM begin mode=%d\n", mode);
	memset(&bdev, 0, sizeof(bdev));
	drm_vma_offset_manager_init(
	    &mgr, DRM_FILE_PAGE_OFFSET_START, DRM_FILE_PAGE_OFFSET_SIZE);
	CHECK(
	    ttm_device_init(&bdev, &funcs, &hw, NULL, &mgr, mode >= 2, mode == 1) == 0);
	bo.bdev = &bdev;
	bo.base.size = 8 * PAGE_SIZE;
	if (mode == 3) {
		CHECK(
		    ttm_tt_init(&tt, &bo, TTM_TT_FLAG_ZERO_ALLOC, ttm_cached, 0) == 0);
	} else
		CHECK(
		    ttm_sg_tt_init(&tt, &bo, TTM_TT_FLAG_ZERO_ALLOC, ttm_cached) == 0);
	for (r = 0; r < 4; r++) {
		CHECK(ttm_tt_populate(&bdev, &tt, &ctx) == 0);
		for (i = 0; i < 8; i++) {
			unsigned *p = page_address(tt.pages[i]);
			CHECK(p);
			if (tt.dma_address)
				CHECK(tt.dma_address[i] ==
				      VM_PAGE_TO_PHYS((vm_page_t)tt.pages[i]));
			if (mode && tt.dma_address)
				CHECK(tt.dma_address[i] <= 0xffffffffULL);
			CHECK(!p[0] && !p[PAGE_SIZE / 4 - 1]);
			p[0] = 0x13570000 + i;
			p[PAGE_SIZE / 4 - 1] = 0x98760000 + i;
		}
		CHECK(ttm_tt_swapout(&bdev, &tt, GFP_KERNEL) == 8);
		CHECK(!ttm_tt_is_populated(&tt));
		CHECK(ttm_tt_populate(&bdev, &tt, &ctx) == 0);
		for (i = 0; i < 8; i++) {
			unsigned *p = page_address(tt.pages[i]);
			CHECK(p[0] == 0x13570000 + i &&
			      p[PAGE_SIZE / 4 - 1] == 0x98760000 + i);
		}
		ttm_tt_unpopulate(&bdev, &tt);
		for (i = 0; i < 8; i++)
			CHECK(!tt.dma && !tt.pages[i] &&
			      (!tt.dma_address || !tt.dma_address[i]));
	}
	ttm_tt_fini(&tt);
	ttm_device_fini(&bdev);
	drm_vma_offset_manager_destroy(&mgr);
	kprintf("TTM PASS mode=%d allocation, zero fill, swap, restore and release\n",
	    mode);
	return 0;
}
#include "move.inc"
static int
probe_event(module_t mod, int type, void *arg)
{
	if (type != MOD_LOAD)
		return 0;
	int ret = testsched();
	ret |= testmove();
	for (int i = 0; i < 4; i++)
		ret |= testtt(i);
	if (ret)
		kprintf("TS FAILED\n");
	return 0;
}
static moduledata_t tsprobe = {"drm_ts_probe", probe_event, NULL};
DECLARE_MODULE(drm_ts_probe, tsprobe, SI_SUB_DRIVERS, SI_ORDER_MIDDLE);
