/*
 * \author Rickard E. (Rik) Faith <faith@valinux.com>
 * \author Daryll Strauss <daryll@valinux.com>
 * \author Gareth Hughes <gareth@valinux.com>
 */

/*
 * Created: Mon Jan  4 08:58:31 1999 by faith@valinux.com
 *
 * Copyright 1999 Precision Insight, Inc., Cedar Park, Texas.
 * Copyright 2000 VA Linux Systems, Inc., Sunnyvale, California.
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * VA LINUX SYSTEMS AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

#include <sys/uio.h>
#include <linux/anon_inodes.h>
#include <linux/dma-fence.h>
#include <linux/export.h>
#include <linux/file.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/vga_switcheroo.h>

#include <drm/drm_client_event.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_print.h>
#include <drm/drm_debugfs.h>

#include "drm_crtc_internal.h"
#include "drm_internal.h"
#include <sys/conf.h>
#include <sys/device.h>
#include <drm/drm_ioctl.h>

/* from BKL pushdown */
DEFINE_MUTEX(drm_global_mutex);

bool drm_dev_needs_global_mutex(struct drm_device *dev)
{
	/*
	 * The deprecated ->load callback must be called after the driver is
	 * already registered. This means such drivers rely on the BKL to make
	 * sure an open can't proceed until the driver is actually fully set up.
	 * Similar hilarity holds for the unload callback.
	 */
	if (dev->driver->load || dev->driver->unload)
		return true;

	return false;
}

/**
 * DOC: file operations
 *
 * Drivers must define the file operations structure that forms the DRM
 * userspace API entry point, even though most of those operations are
 * implemented in the DRM core. The resulting &struct file_operations must be
 * stored in the &drm_driver.fops field. The mandatory functions are drm_open(),
 * drm_read(), drm_ioctl() and drm_compat_ioctl() if CONFIG_COMPAT is enabled
 * Note that drm_compat_ioctl will be NULL if CONFIG_COMPAT=n, so there's no
 * need to sprinkle #ifdef into the code. Drivers which implement private ioctls
 * that require 32/64 bit compatibility support must provide their own
 * &file_operations.compat_ioctl handler that processes private ioctls and calls
 * drm_compat_ioctl() for core ioctls.
 *
 * In addition drm_read() and drm_poll() provide support for DRM events. DRM
 * events are a generic and extensible means to send asynchronous events to
 * userspace through the file descriptor. They are used to send vblank event and
 * page flip completions by the KMS API. But drivers can also use it for their
 * own needs, e.g. to signal completion of rendering.
 *
 * For the driver-side event interface see drm_event_reserve_init() and
 * drm_send_event() as the main starting points.
 *
 * The memory mapping implementation will vary depending on how the driver
 * manages memory. For GEM-based drivers this is drm_gem_mmap().
 *
 * No other file operations are supported by the DRM userspace API. Overall the
 * following is an example &file_operations structure::
 *
 *     static const example_drm_fops = {
 *             .owner = THIS_MODULE,
 *             .open = drm_open,
 *             .release = drm_release,
 *             .unlocked_ioctl = drm_ioctl,
 *             .compat_ioctl = drm_compat_ioctl, // NULL if CONFIG_COMPAT=n
 *             .poll = drm_poll,
 *             .read = drm_read,
 *             .mmap = drm_gem_mmap,
 *     };
 *
 * For plain GEM based drivers there is the DEFINE_DRM_GEM_FOPS() macro, and for
 * DMA based drivers there is the DEFINE_DRM_GEM_DMA_FOPS() macro to make this
 * simpler.
 *
 * The driver's &file_operations must be stored in &drm_driver.fops.
 *
 * For driver-private IOCTL handling see the more detailed discussion in
 * :ref:`IOCTL support in the userland interfaces chapter<drm_driver_ioctl>`.
 */

/**
 * drm_file_alloc - allocate file context
 * @minor: minor to allocate on
 *
 * This allocates a new DRM file context. It is not linked into any context and
 * can be used by the caller freely. Note that the context keeps a pointer to
 * @minor, so it must be freed before @minor is.
 *
 * RETURNS:
 * Pointer to newly allocated context, ERR_PTR on failure.
 */
struct drm_file *drm_file_alloc(struct drm_minor *minor)
{
	static atomic64_t ident;
	struct drm_device *dev = minor->dev;
	struct drm_file *file;
	int ret;

	file = kzalloc(sizeof(*file), GFP_KERNEL);
	if (!file)
		return ERR_PTR(-ENOMEM);

	/* Get a unique identifier for fdinfo: */
	file->client_id = atomic64_inc_return(&ident);
#ifdef __linux__
	rcu_assign_pointer(file->pid, get_pid(task_tgid(current)));
#endif
	file->minor = minor;
	file->pid = curproc->p_pid;

	/* for compatibility root is always authenticated */
	file->authenticated = capable(CAP_SYS_ADMIN);

	INIT_LIST_HEAD(&file->lhead);
	INIT_LIST_HEAD(&file->fbs);
	rw_init(&file->fbs_lock, "fbslk");
	INIT_LIST_HEAD(&file->blobs);
	INIT_LIST_HEAD(&file->pending_event_list);
	INIT_LIST_HEAD(&file->event_list);
	init_waitqueue_head(&file->event_wait);
	file->event_space = 4096; /* set aside 4k for event buffer */

	lockinit(&file->master_lookup_lock, "drm", 0, 0);
	rw_init(&file->event_read_lock, "evread");
	rw_init(&file->client_name_lock, "fclnm");

	if (drm_core_check_feature(dev, DRIVER_GEM))
		drm_gem_open(dev, file);

	if (drm_core_check_feature(dev, DRIVER_SYNCOBJ))
		drm_syncobj_open(file);

	drm_prime_init_file_private(&file->prime);

	if (!drm_core_check_feature(dev, DRIVER_COMPUTE_ACCEL))
		drm_debugfs_clients_add(file);

	if (dev->driver->open) {
		ret = dev->driver->open(dev, file);
		if (ret < 0)
			goto out_prime_destroy;
	}

	return file;

out_prime_destroy:
	drm_prime_destroy_file_private(&file->prime);
	if (drm_core_check_feature(dev, DRIVER_SYNCOBJ))
		drm_syncobj_release(file);
	if (drm_core_check_feature(dev, DRIVER_GEM))
		drm_gem_release(dev, file);

	if (!drm_core_check_feature(dev, DRIVER_COMPUTE_ACCEL))
		drm_debugfs_clients_remove(file);

	mutex_destroy(&file->event_wait.lock);
	mutex_destroy(&file->event_read_lock);
	mutex_destroy(&file->master_lookup_lock);
	mutex_destroy(&file->fbs_lock);
	mutex_destroy(&file->client_name_lock);
	kfree(file);

	return ERR_PTR(ret);
}

static void drm_events_release(struct drm_file *file_priv)
{
	struct drm_device *dev = file_priv->minor->dev;
	struct drm_pending_event *e, *et;
	unsigned long flags;

	spin_lock_irqsave(&dev->event_lock, flags);

	/* Unlink pending events */
	list_for_each_entry_safe(e, et, &file_priv->pending_event_list,
				 pending_link) {
		list_del(&e->pending_link);
		e->file_priv = NULL;
	}

	/* Remove unconsumed events */
	list_for_each_entry_safe(e, et, &file_priv->event_list, link) {
		list_del(&e->link);
		kfree(e);
	}

	spin_unlock_irqrestore(&dev->event_lock, flags);
}

/**
 * drm_file_free - free file context
 * @file: context to free, or NULL
 *
 * This destroys and deallocates a DRM file context previously allocated via
 * drm_file_alloc(). The caller must make sure to unlink it from any contexts
 * before calling this.
 *
 * If NULL is passed, this is a no-op.
 */
void drm_file_free(struct drm_file *file)
{
	struct drm_device *dev;

	if (!file)
		return;

	dev = file->minor->dev;

#ifdef __linux__
	drm_dbg_core(dev, "comm=\"%s\", pid=%d, dev=0x%lx, open_count=%d\n",
		     current->comm, task_pid_nr(current),
		     (long)old_encode_dev(file->minor->kdev->devt),
		     atomic_read(&dev->open_count));
#else
	drm_dbg_core(dev, "pid=%d, dev=0x%lx, open_count=%d\n",
		     task_pid_nr(current), (long)&dev->dev,
		     atomic_read(&dev->open_count));
#endif

	if (!drm_core_check_feature(dev, DRIVER_COMPUTE_ACCEL))
		drm_debugfs_clients_remove(file);

	drm_events_release(file);

	if (drm_core_check_feature(dev, DRIVER_MODESET)) {
		drm_fb_release(file);
		drm_property_destroy_user_blobs(dev, file);
	}

	if (drm_core_check_feature(dev, DRIVER_SYNCOBJ))
		drm_syncobj_release(file);

	if (drm_core_check_feature(dev, DRIVER_GEM))
		drm_gem_release(dev, file);

	if (drm_is_primary_client(file))
		drm_master_release(file);

	if (dev->driver->postclose)
		dev->driver->postclose(dev, file);

	drm_prime_destroy_file_private(&file->prime);

	WARN_ON(!list_empty(&file->event_list));

	mutex_destroy(&file->event_wait.lock);
	mutex_destroy(&file->event_read_lock);
	mutex_destroy(&file->master_lookup_lock);
	mutex_destroy(&file->fbs_lock);

	mutex_destroy(&file->client_name_lock);
	kfree(file->client_name);

	kfree(file);
}

void drm_file_update_pid(struct drm_file *priv)
{
	if (!priv->was_master)
		WRITE_ONCE(priv->pid, curproc->p_pid);
}

/* ERESTARTSYS leaves the restart decision to the signal disposition. */
int
drm_errno_native(int ret)
{
	if (ret == -ERESTARTSYS || ret == ERESTARTSYS)
		return iscaught(curthread->td_lwp) == EINTR ? EINTR : ERESTART;
	return ret < 0 ? -ret : ret;
}

/* devfs owns one drm_file for the lifetime of each open file description. */
static int
drm_open_native(struct dev_open_args *ap)
{
	struct file *fp = ap->a_fpp ? *ap->a_fpp : NULL;
	struct drm_minor *node;
	struct drm_device *dev;
	struct drm_file *priv;
	int ret, idx;

	if (!fp || (ap->a_oflags & O_EXCL))
		return EINVAL;
	node = drm_minor_acquire(&drm_minors_xa, minor(ap->a_head.a_dev));
	if (IS_ERR(node))
		return -PTR_ERR(node);
	dev = node->dev;
	mutex_lock(&drm_global_mutex);
	if (node->node != ap->a_head.a_dev || !dev->registered ||
	    !drm_dev_enter(dev, &idx)) {
		mutex_unlock(&drm_global_mutex);
		drm_minor_release(node);
		return ENODEV;
	}
	priv = drm_file_alloc(node);
	if (IS_ERR(priv)) {
		ret = PTR_ERR(priv);
		goto out;
	}
	priv->filp = fp;
	if (drm_is_primary_client(priv)) {
		ret = drm_master_open(priv);
		if (ret) {
			drm_file_free(priv);
			goto out;
		}
	}
	fp->private_data = priv;
	mutex_lock(&dev->filelist_mutex);
	list_add(&priv->lhead, &dev->filelist);
	mutex_unlock(&dev->filelist_mutex);
	atomic_inc(&dev->open_count);
	if (dev->dev->bsddev)
		device_busy(dev->dev->bsddev);
	ret = 0;
out:
	mutex_unlock(&drm_global_mutex);
	drm_dev_exit(idx);
	if (ret)
		drm_minor_release(node);
	return drm_errno_native(ret);
}

static int
drm_close_native(struct dev_close_args *ap)
{
	struct drm_file *priv;
	struct drm_minor *minor;
	struct drm_device *dev;
	int idx;

	if (!ap->a_fp)
		return 0;
	mutex_lock(&drm_global_mutex);
	priv = ap->a_fp->private_data;
	if (!priv) {
		mutex_unlock(&drm_global_mutex);
		return 0;
	}
	minor = priv->minor;
	dev = minor->dev;
	ap->a_fp->private_data = NULL;
	if (dev->driver->file_close)
		dev->driver->file_close(priv);
	mutex_lock(&dev->filelist_mutex);
	list_del(&priv->lhead);
	mutex_unlock(&dev->filelist_mutex);
	drm_file_free(priv);
	if (atomic_dec_and_test(&dev->open_count) && drm_dev_enter(dev, &idx)) {
		drm_client_dev_restore(dev, false);
		drm_dev_exit(idx);
	}
	if (dev->dev->bsddev)
		device_unbusy(dev->dev->bsddev);
	mutex_unlock(&drm_global_mutex);
	drm_minor_release(minor);
	return 0;
}

static int
drm_read_native(struct dev_read_args *ap)
{
	struct drm_file *priv = ap->a_fp->private_data;
	struct drm_device *dev = priv->minor->dev;
	struct uio *uio = ap->a_uio;
	size_t initial = uio->uio_resid;
	unsigned long flags;
	int ret = 0;

	if (!initial)
		return 0;
	ret = mutex_lock_interruptible(&priv->event_read_lock);
	if (ret)
		return drm_errno_native(ret);
	for (;;) {
		struct drm_pending_event *e;
		unsigned int len;

		spin_lock_irqsave(&dev->event_lock, flags);
		if (list_empty(&priv->event_list)) {
			spin_unlock_irqrestore(&dev->event_lock, flags);
			if (uio->uio_resid != initial || dev->unplugged)
				break;
			if (ap->a_fp->f_flag & O_NONBLOCK) {
				ret = EAGAIN;
				break;
			}
			mutex_unlock(&priv->event_read_lock);
			ret = wait_event_interruptible(priv->event_wait,
			    READ_ONCE(priv->event_bytes) || READ_ONCE(dev->unplugged));
			if (ret)
				return drm_errno_native(ret);
			ret = mutex_lock_interruptible(&priv->event_read_lock);
			if (ret)
				return drm_errno_native(ret);
			continue;
		}
		e = list_first_entry(&priv->event_list, struct drm_pending_event, link);
		len = e->event->length;
		if (len > uio->uio_resid) {
			spin_unlock_irqrestore(&dev->event_lock, flags);
			break;
		}
		list_del(&e->link);
		priv->event_bytes -= len;
		spin_unlock_irqrestore(&dev->event_lock, flags);
		ret = uiomove((caddr_t)e->event, len, uio);
		spin_lock_irqsave(&dev->event_lock, flags);
		if (ret) {
			list_add(&e->link, &priv->event_list);
			priv->event_bytes += len;
			spin_unlock_irqrestore(&dev->event_lock, flags);
			if (uio->uio_resid != initial)
				ret = 0;
			break;
		}
		priv->event_space += len;
		spin_unlock_irqrestore(&dev->event_lock, flags);
		kfree(e);
	}
	mutex_unlock(&priv->event_read_lock);
	return ret;
}

static int
drm_event_ready(struct knote *kn, long hint)
{
	struct drm_file *priv = (void *)kn->kn_hook;

	if (READ_ONCE(priv->minor->dev->unplugged))
		kn->kn_flags |= EV_EOF | EV_HUP;
	/* DRM descriptors are always write-ready, independent of queued events. */
	if (kn->kn_filter == EVFILT_WRITE) {
		kn->kn_data = READ_ONCE(priv->event_space);
		return 1;
	}
	/* A queued event must not wake a hangup-only poll. */
	if (kn->kn_sfflags & NOTE_HUPONLY)
		return (kn->kn_flags & EV_HUP) != 0;
	kn->kn_data = READ_ONCE(priv->event_bytes);
	return kn->kn_data || (kn->kn_flags & EV_EOF);
}

static void
drm_event_detach(struct knote *kn)
{
	struct drm_file *priv = (void *)kn->kn_hook;

	knote_remove(&priv->dkq.ki_note, kn);
}

static int
drm_kqfilter_native(struct dev_kqfilter_args *ap)
{
	static struct filterops ops = {
		FILTEROP_MPSAFE | FILTEROP_ISFD, NULL, drm_event_detach, drm_event_ready
	};
	struct drm_file *priv = ap->a_fp->private_data;
	struct knote *kn = ap->a_kn;

	if (kn->kn_filter != EVFILT_READ && kn->kn_filter != EVFILT_WRITE) {
		ap->a_result = EOPNOTSUPP;
		return 0;
	}
	kn->kn_fop = &ops;
	kn->kn_hook = (caddr_t)priv;
	knote_insert(&priv->dkq.ki_note, kn);
	ap->a_result = 0;
	return 0;
}

static int
drm_ioctl_native(struct dev_ioctl_args *ap)
{
	struct drm_file *priv = ap->a_fp->private_data;
	int idx, ret;

	if (!drm_dev_enter(priv->minor->dev, &idx))
		return ENODEV;
	ret = drm_ioctl(ap->a_fp, ap->a_cmd, (unsigned long)ap->a_data);
	drm_dev_exit(idx);
	return drm_errno_native(ret);
}

static int
drm_mmap_native(struct dev_mmap_single_args *ap)
{
	struct drm_file *priv = ap->a_fp->private_data;
	struct drm_device *dev = priv->minor->dev;
	int idx;

	if (!drm_core_check_feature(dev, DRIVER_GEM) || !dev->vma_offset_manager ||
	    !drm_dev_enter(dev, &idx))
		return ENODEV;
	if (dev->driver->mmap)
		*ap->a_object = dev->driver->mmap(ap->a_fp, ap->a_nprot,
		    *ap->a_offset, ap->a_size);
	else
		*ap->a_object = drm_gem_mmap(ap->a_fp, ap->a_nprot,
		    *ap->a_offset, ap->a_size);
	drm_dev_exit(idx);
	if (!*ap->a_object)
		return EINVAL;
	*ap->a_offset = 0;
	return 0;
}

struct dev_ops drm_cdevsw = {
	{ "drm", 0, D_TRACKCLOSE | D_MPSAFE },
	.d_open = drm_open_native,
	.d_close = drm_close_native,
	.d_read = drm_read_native,
	.d_ioctl = drm_ioctl_native,
	.d_kqfilter = drm_kqfilter_native,
	.d_mmap_single = drm_mmap_native,
};

/**
 * drm_event_reserve_init_locked - init a DRM event and reserve space for it
 * @dev: DRM device
 * @file_priv: DRM file private data
 * @p: tracking structure for the pending event
 * @e: actual event data to deliver to userspace
 *
 * This function prepares the passed in event for eventual delivery. If the event
 * doesn't get delivered (because the IOCTL fails later on, before queuing up
 * anything) then the even must be cancelled and freed using
 * drm_event_cancel_free(). Successfully initialized events should be sent out
 * using drm_send_event() or drm_send_event_locked() to signal completion of the
 * asynchronous event to userspace.
 *
 * If callers embedded @p into a larger structure it must be allocated with
 * kmalloc and @p must be the first member element.
 *
 * This is the locked version of drm_event_reserve_init() for callers which
 * already hold &drm_device.event_lock.
 *
 * RETURNS:
 * 0 on success or a negative error code on failure.
 */
int drm_event_reserve_init_locked(struct drm_device *dev,
				  struct drm_file *file_priv,
				  struct drm_pending_event *p,
				  struct drm_event *e)
{
	if (file_priv->event_space < e->length)
		return -ENOMEM;

	file_priv->event_space -= e->length;

	p->event = e;
	list_add(&p->pending_link, &file_priv->pending_event_list);
	p->file_priv = file_priv;

	return 0;
}
EXPORT_SYMBOL(drm_event_reserve_init_locked);

/**
 * drm_event_reserve_init - init a DRM event and reserve space for it
 * @dev: DRM device
 * @file_priv: DRM file private data
 * @p: tracking structure for the pending event
 * @e: actual event data to deliver to userspace
 *
 * This function prepares the passed in event for eventual delivery. If the event
 * doesn't get delivered (because the IOCTL fails later on, before queuing up
 * anything) then the even must be cancelled and freed using
 * drm_event_cancel_free(). Successfully initialized events should be sent out
 * using drm_send_event() or drm_send_event_locked() to signal completion of the
 * asynchronous event to userspace.
 *
 * If callers embedded @p into a larger structure it must be allocated with
 * kmalloc and @p must be the first member element.
 *
 * Callers which already hold &drm_device.event_lock should use
 * drm_event_reserve_init_locked() instead.
 *
 * RETURNS:
 * 0 on success or a negative error code on failure.
 */
int drm_event_reserve_init(struct drm_device *dev,
			   struct drm_file *file_priv,
			   struct drm_pending_event *p,
			   struct drm_event *e)
{
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&dev->event_lock, flags);
	ret = drm_event_reserve_init_locked(dev, file_priv, p, e);
	spin_unlock_irqrestore(&dev->event_lock, flags);

	return ret;
}
EXPORT_SYMBOL(drm_event_reserve_init);

/**
 * drm_event_cancel_free - free a DRM event and release its space
 * @dev: DRM device
 * @p: tracking structure for the pending event
 *
 * This function frees the event @p initialized with drm_event_reserve_init()
 * and releases any allocated space. It is used to cancel an event when the
 * nonblocking operation could not be submitted and needed to be aborted.
 */
void drm_event_cancel_free(struct drm_device *dev,
			   struct drm_pending_event *p)
{
	unsigned long flags;

	spin_lock_irqsave(&dev->event_lock, flags);
	if (p->file_priv) {
		p->file_priv->event_space += p->event->length;
		list_del(&p->pending_link);
	}
	spin_unlock_irqrestore(&dev->event_lock, flags);

	if (p->fence)
		dma_fence_put(p->fence);

	kfree(p);
}
EXPORT_SYMBOL(drm_event_cancel_free);

static void drm_send_event_helper(struct drm_device *dev,
			   struct drm_pending_event *e, ktime_t timestamp)
{
	assert_spin_locked(&dev->event_lock);

	if (e->completion) {
		complete_all(e->completion);
		e->completion_release(e->completion);
		e->completion = NULL;
	}

	if (e->fence) {
		if (timestamp)
			dma_fence_signal_timestamp(e->fence, timestamp);
		else
			dma_fence_signal(e->fence);
		dma_fence_put(e->fence);
	}

	if (!e->file_priv) {
		kfree(e);
		return;
	}

	list_del(&e->pending_link);
	list_add_tail(&e->link,
		      &e->file_priv->event_list);
	e->file_priv->event_bytes += e->event->length;
	wake_up_interruptible(&e->file_priv->event_wait);
	KNOTE(&e->file_priv->dkq.ki_note, 0);
}

/**
 * drm_send_event_timestamp_locked - send DRM event to file descriptor
 * @dev: DRM device
 * @e: DRM event to deliver
 * @timestamp: timestamp to set for the fence event in kernel's CLOCK_MONOTONIC
 * time domain
 *
 * This function sends the event @e, initialized with drm_event_reserve_init(),
 * to its associated userspace DRM file. Callers must already hold
 * &drm_device.event_lock.
 *
 * Note that the core will take care of unlinking and disarming events when the
 * corresponding DRM file is closed. Drivers need not worry about whether the
 * DRM file for this event still exists and can call this function upon
 * completion of the asynchronous work unconditionally.
 */
void drm_send_event_timestamp_locked(struct drm_device *dev,
				     struct drm_pending_event *e, ktime_t timestamp)
{
	drm_send_event_helper(dev, e, timestamp);
}
EXPORT_SYMBOL(drm_send_event_timestamp_locked);

/**
 * drm_send_event_locked - send DRM event to file descriptor
 * @dev: DRM device
 * @e: DRM event to deliver
 *
 * This function sends the event @e, initialized with drm_event_reserve_init(),
 * to its associated userspace DRM file. Callers must already hold
 * &drm_device.event_lock, see drm_send_event() for the unlocked version.
 *
 * Note that the core will take care of unlinking and disarming events when the
 * corresponding DRM file is closed. Drivers need not worry about whether the
 * DRM file for this event still exists and can call this function upon
 * completion of the asynchronous work unconditionally.
 */
void drm_send_event_locked(struct drm_device *dev, struct drm_pending_event *e)
{
	drm_send_event_helper(dev, e, 0);
}
EXPORT_SYMBOL(drm_send_event_locked);

/**
 * drm_send_event - send DRM event to file descriptor
 * @dev: DRM device
 * @e: DRM event to deliver
 *
 * This function sends the event @e, initialized with drm_event_reserve_init(),
 * to its associated userspace DRM file. This function acquires
 * &drm_device.event_lock, see drm_send_event_locked() for callers which already
 * hold this lock.
 *
 * Note that the core will take care of unlinking and disarming events when the
 * corresponding DRM file is closed. Drivers need not worry about whether the
 * DRM file for this event still exists and can call this function upon
 * completion of the asynchronous work unconditionally.
 */
void drm_send_event(struct drm_device *dev, struct drm_pending_event *e)
{
	unsigned long irqflags;

	spin_lock_irqsave(&dev->event_lock, irqflags);
	drm_send_event_helper(dev, e, 0);
	spin_unlock_irqrestore(&dev->event_lock, irqflags);
}
EXPORT_SYMBOL(drm_send_event);

void drm_fdinfo_print_size(struct drm_printer *p,
			   const char *prefix,
			   const char *stat,
			   const char *region,
			   u64 sz)
{
	const char *units[] = {"", " KiB", " MiB"};
	unsigned u;

	for (u = 0; u < ARRAY_SIZE(units) - 1; u++) {
		if (sz == 0 || !IS_ALIGNED(sz, 1024))
			break;
		sz = div_u64(sz, 1024);
	}

	drm_printf(p, "%s-%s-%s:\t%llu%s\n",
		   prefix, stat, region, sz, units[u]);
}
EXPORT_SYMBOL(drm_fdinfo_print_size);

int drm_memory_stats_is_zero(const struct drm_memory_stats *stats)
{
	return (stats->shared == 0 &&
		stats->private == 0 &&
		stats->resident == 0 &&
		stats->purgeable == 0 &&
		stats->active == 0);
}
EXPORT_SYMBOL(drm_memory_stats_is_zero);

/**
 * drm_print_memory_stats - A helper to print memory stats
 * @p: The printer to print output to
 * @stats: The collected memory stats
 * @supported_status: Bitmask of optional stats which are available
 * @region: The memory region
 *
 */
void drm_print_memory_stats(struct drm_printer *p,
			    const struct drm_memory_stats *stats,
			    enum drm_gem_object_status supported_status,
			    const char *region)
{
	const char *prefix = "drm";

	drm_fdinfo_print_size(p, prefix, "total", region,
			      stats->private + stats->shared);
	drm_fdinfo_print_size(p, prefix, "shared", region, stats->shared);

	if (supported_status & DRM_GEM_OBJECT_ACTIVE)
		drm_fdinfo_print_size(p, prefix, "active", region, stats->active);

	if (supported_status & DRM_GEM_OBJECT_RESIDENT)
		drm_fdinfo_print_size(p, prefix, "resident", region,
				      stats->resident);

	if (supported_status & DRM_GEM_OBJECT_PURGEABLE)
		drm_fdinfo_print_size(p, prefix, "purgeable", region,
				      stats->purgeable);
}
EXPORT_SYMBOL(drm_print_memory_stats);

/**
 * drm_show_memory_stats - Helper to collect and show standard fdinfo memory stats
 * @p: the printer to print output to
 * @file: the DRM file
 *
 * Helper to iterate over GEM objects with a handle allocated in the specified
 * file.
 */
void drm_show_memory_stats(struct drm_printer *p, struct drm_file *file)
{
	struct drm_gem_object *obj;
	struct drm_memory_stats status = {};
	enum drm_gem_object_status supported_status = 0;
	int id;

	spin_lock(&file->table_lock);
	idr_for_each_entry (&file->object_idr, obj, id) {
		enum drm_gem_object_status s = 0;
		size_t add_size = (obj->funcs && obj->funcs->rss) ?
			obj->funcs->rss(obj) : obj->size;

		if (obj->funcs && obj->funcs->status) {
			s = obj->funcs->status(obj);
			supported_status |= s;
		}

		if (drm_gem_object_is_shared_for_memory_stats(obj))
			status.shared += obj->size;
		else
			status.private += obj->size;

		if (s & DRM_GEM_OBJECT_RESIDENT) {
			status.resident += add_size;
		} else {
			/* If already purged or not yet backed by pages, don't
			 * count it as purgeable:
			 */
			s &= ~DRM_GEM_OBJECT_PURGEABLE;
		}

		if (!dma_resv_test_signaled(obj->resv, dma_resv_usage_rw(true))) {
			status.active += add_size;
			supported_status |= DRM_GEM_OBJECT_ACTIVE;

			/* If still active, don't count as purgeable: */
			s &= ~DRM_GEM_OBJECT_PURGEABLE;
		}

		if (s & DRM_GEM_OBJECT_PURGEABLE)
			status.purgeable += add_size;
	}
	spin_unlock(&file->table_lock);

	drm_print_memory_stats(p, &status, supported_status, "memory");
}
EXPORT_SYMBOL(drm_show_memory_stats);

/**
 * drm_show_fdinfo - helper for drm file fops
 * @m: output stream
 * @f: the device file instance
 *
 * Helper to implement fdinfo, for userspace to query usage stats, etc, of a
 * process using the GPU.  See also &drm_driver.show_fdinfo.
 *
 * For text output format description please see Documentation/gpu/drm-usage-stats.rst
 */
void drm_show_fdinfo(struct seq_file *m, struct file *f)
{
	STUB();
#ifdef notyet
	struct drm_file *file = f->private_data;
	struct drm_device *dev = file->minor->dev;
	struct drm_printer p = drm_seq_file_printer(m);
	int idx;

	if (!drm_dev_enter(dev, &idx))
		return;

	drm_printf(&p, "drm-driver:\t%s\n", dev->driver->name);
	drm_printf(&p, "drm-client-id:\t%llu\n", file->client_id);

	if (dev_is_pci(dev->dev)) {
		struct pci_dev *pdev = to_pci_dev(dev->dev);

		drm_printf(&p, "drm-pdev:\t%04x:%02x:%02x.%d\n",
			   pci_domain_nr(pdev->bus), pdev->bus->number,
			   PCI_SLOT(pdev->devfn), PCI_FUNC(pdev->devfn));
	}

	mutex_lock(&file->client_name_lock);
	if (file->client_name)
		drm_printf(&p, "drm-client-name:\t%s\n", file->client_name);
	mutex_unlock(&file->client_name_lock);

	if (dev->driver->show_fdinfo)
		dev->driver->show_fdinfo(&p, file);

	drm_dev_exit(idx);
#endif
}
EXPORT_SYMBOL(drm_show_fdinfo);

/**
 * drm_file_err - log process name, pid and client_name associated with a drm_file
 * @file_priv: context of interest for process name and pid
 * @fmt: printf() like format string
 *
 * Helper function for clients which needs to log process details such
 * as name and pid etc along with user logs.
 */
void drm_file_err(struct drm_file *priv, const char *fmt, ...)
{
	va_list args;

	mutex_lock(&priv->client_name_lock);
	kprintf("[drm] pid %d client %llu (%s): ", READ_ONCE(priv->pid),
	    priv->client_id, priv->client_name ?: "Unset");
	va_start(args, fmt);
	kvprintf(fmt, args);
	va_end(args);
	mutex_unlock(&priv->client_name_lock);
}
EXPORT_SYMBOL(drm_file_err);

/**
 * mock_drm_getfile - Create a new struct file for the drm device
 * @minor: drm minor to wrap (e.g. #drm_device.primary)
 * @flags: file creation mode (O_RDWR etc)
 *
 * This create a new struct file that wraps a DRM file context around a
 * DRM minor. This mimicks userspace opening e.g. /dev/dri/card0, but without
 * invoking userspace. The struct file may be operated on using its f_op
 * (the drm_device.driver.fops) to mimick userspace operations, or be supplied
 * to userspace facing functions as an internal/anonymous client.
 *
 * RETURNS:
 * Pointer to newly created struct file, ERR_PTR on failure.
 */
struct file *mock_drm_getfile(struct drm_minor *minor, unsigned int flags)
{
	STUB();
	return ERR_PTR(-ENOSYS);
#ifdef notyet
	struct drm_device *dev = minor->dev;
	struct drm_file *priv;
	struct file *file;

	priv = drm_file_alloc(minor);
	if (IS_ERR(priv))
		return ERR_CAST(priv);

	file = anon_inode_getfile("drm", dev->driver->fops, priv, flags);
	if (IS_ERR(file)) {
		drm_file_free(priv);
		return file;
	}

	/* Everyone shares a single global address space */
	file->f_mapping = dev->anon_inode->i_mapping;

	drm_dev_get(dev);
	priv->filp = file;

	return file;
#endif
}
EXPORT_SYMBOL_FOR_TESTS_ONLY(mock_drm_getfile);
