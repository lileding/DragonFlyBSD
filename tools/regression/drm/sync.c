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
static struct lock test_lock = LOCK_INITIALIZER("probe", 0, 0);
static const struct dma_fence_ops test_ops = {0};
static struct drm_driver drv = {.driver_features = DRIVER_SYNCOBJ};
static struct drm_device dev = {.driver = &drv, .driver_features = DRIVER_SYNCOBJ};
static struct drm_file a, b;
#define CHECK(x)                                                                       \
	do {                                                                           \
		if (!(x)) {                                                            \
			kprintf("SYNCOBJ FAIL line %d: %s\n", __LINE__, #x);           \
			return EINVAL;                                                 \
		}                                                                      \
	} while (0)
static int
probe_event(module_t mod, int type, void *arg)
{
	struct drm_syncobj_handle h = {0};
	struct drm_syncobj_create c = {0};
	struct drm_syncobj_destroy d = {0};
	struct drm_syncobj *obj, *alias;
	int fd, i;
	if (type != MOD_LOAD)
		return 0;
	drm_syncobj_open(&a);
	drm_syncobj_open(&b);
	h.fd = -1;
	CHECK(drm_syncobj_fd_to_handle_ioctl(&dev, &h, &b) == -EINVAL);
	h.fd = 1;
	CHECK(drm_syncobj_fd_to_handle_ioctl(&dev, &h, &b) == -EINVAL);
	CHECK(drm_syncobj_handle_to_fd_ioctl(&dev, &h, &a) == -EINVAL);
	for (i = 0; i < 64; i++) {
		CHECK(drm_syncobj_create_ioctl(&dev, &c, &a) == 0);
		obj = drm_syncobj_find(&a, c.handle);
		CHECK(obj && kref_read(&obj->refcount) == 2);
		h.handle = c.handle;
		CHECK(drm_syncobj_handle_to_fd_ioctl(&dev, &h, &a) == 0);
		fd = h.fd;
		CHECK(curproc->p_fd->fd_files[fd].fileflags & UF_EXCLOSE);
		CHECK(kref_read(&obj->refcount) == 3);
		d.handle = c.handle;
		CHECK(drm_syncobj_destroy_ioctl(&dev, &d, &a) == 0);
		CHECK(drm_syncobj_fd_to_handle_ioctl(&dev, &h, &b) == 0);
		CHECK(kern_close(fd) == 0);
		CHECK(drm_syncobj_fd_to_handle_ioctl(&dev, &h, &a) == -EINVAL);
		alias = drm_syncobj_find(&b, h.handle);
		CHECK(alias == obj);
		drm_syncobj_put(alias);
		d.handle = h.handle;
		CHECK(drm_syncobj_destroy_ioctl(&dev, &d, &b) == 0);
		CHECK(kref_read(&obj->refcount) == 1);
		drm_syncobj_put(obj);
	}
	kprintf("OPAQUE PASS 64 roundtrips\n");
	for (i = 0; i < 64; i++) {
		struct dma_fence *f, *got;
		struct sync_file *sf;
		struct drm_syncobj_handle in = {0}, wrong = {0};
		struct drm_syncobj_create dst = {0};
		c.flags = (i & 1) ? DRM_SYNCOBJ_CREATE_SIGNALED : 0;
		CHECK(drm_syncobj_create_ioctl(&dev, &c, &a) == 0);
		CHECK(drm_syncobj_create_ioctl(&dev, &dst, &b) == 0);
		obj = drm_syncobj_find(&a, c.handle);
		if (c.flags) {
			f = drm_syncobj_fence_get(obj);
			CHECK(f && dma_fence_is_signaled(f));
		} else {
			f = kzalloc(sizeof(*f), GFP_KERNEL);
			CHECK(f != NULL);
			dma_fence_init(f, &test_ops, &test_lock, 42, i);
			drm_syncobj_replace_fence(obj, f);
		}
		CHECK(kref_read(&f->refcount) == 2);
		sf = sync_file_create(f);
		CHECK(sf && kref_read(&f->refcount) == 3);
		fput(sf->file);
		CHECK(kref_read(&f->refcount) == 2);
		h.flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE;
		h.handle = dst.handle;
		CHECK(drm_syncobj_handle_to_fd_ioctl(&dev, &h, &b) == -EINVAL);
		h.handle = c.handle;
		CHECK(drm_syncobj_handle_to_fd_ioctl(&dev, &h, &a) == 0);
		fd = h.fd;
		CHECK(curproc->p_fd->fd_files[fd].fileflags & UF_EXCLOSE);
		CHECK(kref_read(&f->refcount) == 3);
		wrong.fd = fd;
		CHECK(drm_syncobj_fd_to_handle_ioctl(&dev, &wrong, &b) == -EINVAL);
		CHECK(drm_syncobj_get_fd(obj, &wrong.fd) == 0);
		CHECK(sync_file_get_fence(wrong.fd) == NULL);
		CHECK(kern_close(wrong.fd) == 0);
		drm_syncobj_replace_fence(obj, NULL);
		drm_syncobj_put(obj);
		d.handle = c.handle;
		CHECK(drm_syncobj_destroy_ioctl(&dev, &d, &a) == 0);
		in.flags = DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE;
		in.fd = fd;
		CHECK(drm_syncobj_fd_to_handle_ioctl(&dev, &in, &b) == -ENOENT);
		in.handle = dst.handle;
		CHECK(drm_syncobj_fd_to_handle_ioctl(&dev, &in, &b) == 0);
		CHECK(kern_close(fd) == 0);
		CHECK(drm_syncobj_fd_to_handle_ioctl(&dev, &in, &b) == -EINVAL);
		CHECK(drm_syncobj_find_fence(&b, dst.handle, 0, 0, &got) == 0);
		CHECK(got == f);
		if (c.flags == 0) {
			CHECK(!dma_fence_is_signaled(got));
			CHECK(dma_fence_signal(f) == 0);
			CHECK(dma_fence_is_signaled(got));
		}
		dma_fence_put(got);
		d.handle = dst.handle;
		CHECK(drm_syncobj_destroy_ioctl(&dev, &d, &b) == 0);
		CHECK(kref_read(&f->refcount) == 1);
		dma_fence_put(f);
	}
	kprintf("SYNC_FILE PASS 32 pending + 32 signaled snapshots, close, rollback, "
	        "CLOEXEC, invalid types\n");
	drm_syncobj_release(&a);
	drm_syncobj_release(&b);
	kprintf("SYNCOBJ PASS 64 roundtrips, references, CLOEXEC and negative cases\n");
	return 0;
}
static moduledata_t probe = {"drm_sync_probe", probe_event, NULL};
DECLARE_MODULE(drm_sync_probe, probe, SI_SUB_DRIVERS, SI_ORDER_MIDDLE);
