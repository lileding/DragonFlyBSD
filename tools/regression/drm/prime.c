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
#define CHECK(x)                                                                       \
	do {                                                                           \
		if (!(x)) {                                                            \
			kprintf("PRIME FAIL line %d: %s\n", __LINE__, #x);             \
			return EINVAL;                                                 \
		}                                                                      \
	} while (0)
static struct drm_driver drv = {.driver_features = DRIVER_GEM,
    .gem_prime_import_sg_table = drm_gem_dma_prime_import_sg_table};
static struct device hw[2];
static struct drm_device dev[2];
static struct drm_file file[2];
static struct drm_vma_offset_manager mgr[2];
static int mode, events, badlock;
static struct scatterlist sg[2];
static struct sg_table table = {.sgl = sg, .nents = 2, .orig_nents = 2};
static void
release_buf(struct dma_buf *buf)
{
	events = events * 10 + 5;
}
static int
attach_buf(struct dma_buf *buf, struct dma_buf_attachment *att)
{
	events = events * 10 + 1;
	return mode == 1 ? -EBUSY : 0;
}
static void
detach_buf(struct dma_buf *buf, struct dma_buf_attachment *att)
{
	events = events * 10 + 4;
}
static struct sg_table *
map_buf(struct dma_buf_attachment *att, enum dma_data_direction dir)
{
	events = events * 10 + 2;
	if (dir != DMA_BIDIRECTIONAL || !lockowned(&att->dmabuf->resv->lock.base))
		badlock++;
	if (mode == 2)
		return ERR_PTR(-EIO);
	if (mode == 3)
		return NULL;
	sg_init_table(sg, 2);
	sg_dma_len(&sg[0]) = sg_dma_len(&sg[1]) = PAGE_SIZE;
	sg_dma_address(&sg[0]) = PAGE_SIZE;
	sg_dma_address(&sg[1]) = (mode == 4 ? 3 : 2) * PAGE_SIZE;
	return &table;
}
static void
unmap_buf(
    struct dma_buf_attachment *att, struct sg_table *sgt, enum dma_data_direction dir)
{
	events = events * 10 + 3;
	if (dir != DMA_BIDIRECTIONAL || sgt != &table ||
	    !lockowned(&att->dmabuf->resv->lock.base))
		badlock++;
}
static const struct dma_buf_ops ops = {.release = release_buf,
    .attach = attach_buf,
    .detach = detach_buf,
    .map_dma_buf = map_buf,
    .unmap_dma_buf = unmap_buf};
static int
test_rollback(void)
{
	struct dma_resv resv;
	struct dma_buf_export_info info = {
	    .ops = &ops, .resv = &resv, .size = 2 * PAGE_SIZE};
	const int errors[] = {EINVAL, EBUSY, EIO, ENOMEM, EINVAL, 0};
	const int expected[] = {5, 15, 1245, 1245, 12345, 12345};
	dma_resv_init(&resv);
	for (mode = 0; mode < 6; mode++) {
		struct dma_buf *buf = dma_buf_export(&info);
		struct drm_gem_object *obj;
		CHECK(!IS_ERR_OR_NULL(buf));
		events = 0;
		drv.gem_prime_import_sg_table =
		    mode ? drm_gem_dma_prime_import_sg_table : NULL;
		obj = drm_gem_prime_import(&dev[1], buf);
		if (errors[mode])
			CHECK(IS_ERR(obj) && PTR_ERR(obj) == -errors[mode]);
		else {
			CHECK(!IS_ERR_OR_NULL(obj));
			CHECK(obj->resv == &resv && events == 12);
			drm_gem_object_put(obj);
		}
		dma_buf_put(buf);
		CHECK(events == expected[mode] && !badlock);
	}
	dma_resv_fini(&resv);
	kprintf("PRIME PASS callback order, locks, missing importer, attach/map "
	        "failures, fragmented rejection, contiguous SG\n");
	return 0;
}
static int
probe_event(module_t mod, int type, void *arg)
{
	int i;
	if (type != MOD_LOAD)
		return 0;
	for (i = 0; i < 2; i++) {
		dev[i].driver = &drv;
		dev[i].driver_features = DRIVER_GEM;
		dev[i].dev = &hw[i];
		kref_init(&dev[i].ref);
		lockinit(&dev[i].object_name_lock, "test", 0, 0);
		dev[i].vma_offset_manager = &mgr[i];
		drm_vma_offset_manager_init(
		    &mgr[i], DRM_FILE_PAGE_OFFSET_START, DRM_FILE_PAGE_OFFSET_SIZE);
		drm_gem_open(&dev[i], &file[i]);
		drm_prime_init_file_private(&file[i].prime);
	}
	kprintf("PRIME begin\n");
	CHECK(test_rollback() == 0);
	for (i = 0; i < 32; i++) {
		struct drm_gem_dma_object *src, *dst;
		struct drm_gem_object *g, *same;
		struct dma_buf *buf, *reexp;
		struct drm_prime_handle out = {.flags = DRM_CLOEXEC}, in = {0},
		                        again = {0};
		src = drm_gem_dma_create(&dev[0], 2 * PAGE_SIZE);
		CHECK(src != NULL);
		CHECK(drm_gem_handle_create(&file[0], &src->base, &out.handle) == 0);
		CHECK(drm_prime_handle_to_fd_ioctl(&dev[0], &out, &file[0]) == 0);
		CHECK(curproc->p_fd->fd_files[out.fd].fileflags & UF_EXCLOSE);
		buf = dma_buf_get(out.fd);
		CHECK(!IS_ERR_OR_NULL(buf));
		same = drm_gem_prime_import(&dev[0], buf);
		CHECK(same == &src->base);
		drm_gem_object_put(same);
		in.fd = out.fd;
		CHECK(drm_prime_fd_to_handle_ioctl(&dev[1], &in, &file[1]) == 0);
		again.fd = out.fd;
		CHECK(drm_prime_fd_to_handle_ioctl(&dev[1], &again, &file[1]) == 0);
		CHECK(in.handle == again.handle);
		g = drm_gem_object_lookup(&file[1], in.handle);
		CHECK(g && g != &src->base && g->resv == src->base.resv);
		CHECK(
		    g->import_attach->dev == &hw[1] && g->import_attach->dmabuf == buf);
		dst = to_drm_gem_dma_obj(g);
		CHECK(dst->dma_addr == src->dma_addr && dst->dmasize == 2 * PAGE_SIZE);
		CHECK(dst->sgt && dst->sgt->nents == 1);
		CHECK(drm_prime_handle_to_fd_ioctl(&dev[1], &again, &file[1]) == 0);
		reexp = dma_buf_get(again.fd);
		CHECK(reexp == buf);
		dma_buf_put(reexp);
		dma_buf_put(buf);
		CHECK(kern_close(again.fd) == 0);
		CHECK(kern_close(out.fd) == 0);
		CHECK(drm_gem_handle_delete(&file[0], out.handle) == 0);
		CHECK(drm_gem_handle_delete(&file[1], in.handle) == 0);
		CHECK(kref_read(&src->base.refcount) == 2);
		drm_gem_object_put(g);
		CHECK(kref_read(&src->base.refcount) == 1);
		CHECK(kref_read(&dev[0].ref) == 1);
		drm_gem_object_put(&src->base);
	}
	kprintf("PRIME PASS 32 fd roundtrips, same-device, cross-device, cache, "
	        "re-export, lifetime\n");
	for (i = 0; i < 2; i++) {
		drm_gem_release(&dev[i], &file[i]);
		drm_prime_destroy_file_private(&file[i].prime);
		drm_vma_offset_manager_destroy(&mgr[i]);
	}
	return 0;
}
static moduledata_t probe = {"drm_prime_probe", probe_event, NULL};
DECLARE_MODULE(drm_prime_probe, probe, SI_SUB_DRIVERS, SI_ORDER_MIDDLE);
