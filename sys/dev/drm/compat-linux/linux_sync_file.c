/*
 * Copyright (c) 2013 Jonathan Gray <jsg@openbsd.org>
 * Copyright (c) 2015, 2016 Mark Kettenis <kettenis@openbsd.org>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/* DragonFly file operations for the sync files in OpenBSD drm_linux.c. */
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/slab.h>
#include <linux/dma-fence-chain.h>
#include <linux/sync_file.h>
#include <uapi/linux/sync_file.h>
#include <sys/event.h>
#include <drm/drm_anon.h>

struct dragonfly_sync_file {
	struct sync_file base;
	struct dma_fence_cb cb;
	struct klist kq;
	unsigned long flags;
	ino_t inum;
};

static void
syncfile_signal(struct dma_fence *fence, struct dma_fence_cb *cb)
{
	struct dragonfly_sync_file *sf = container_of(cb,
	    struct dragonfly_sync_file, cb);

	KNOTE(&sf->kq, 0);
}

static void
syncfile_detach(struct knote *kn)
{
	struct dragonfly_sync_file *sf = (void *)kn->kn_hook;

	knote_remove(&sf->kq, kn);
}

static int
syncfile_ready(struct knote *kn, long hint)
{
	struct dragonfly_sync_file *sf = (void *)kn->kn_hook;

	/* A completed fence is readable, but never a hangup. */
	if (kn->kn_sfflags & NOTE_HUPONLY)
		return 0;

	/* KNOTE may run with the fence lock held. */
	kn->kn_data = test_bit(DMA_FENCE_FLAG_SIGNALED_BIT,
	    &sf->base.fence->flags) ? 1 : 0;
	return kn->kn_data;
}

static int
syncfile_kqfilter(struct file *fp, struct knote *kn)
{
	static struct filterops ops = {
		FILTEROP_ISFD | FILTEROP_MPSAFE, NULL, syncfile_detach, syncfile_ready
	};
	struct dragonfly_sync_file *sf = fp->f_data;

	if (kn->kn_filter != EVFILT_READ)
		return EOPNOTSUPP;
	kn->kn_fop = &ops;
	kn->kn_hook = (caddr_t)sf;
	knote_insert(&sf->kq, kn);
	/* All pollers share one callback until the last file reference drops. */
	if (!test_and_set_bit(0, &sf->flags) &&
	    dma_fence_add_callback(sf->base.fence, &sf->cb, syncfile_signal))
		KNOTE(&sf->kq, 0);
	return 0;
}

static void
syncfile_fence_info(struct dma_fence *fence, struct sync_fence_info *info)
{
	memset(info, 0, sizeof(*info));
	rcu_read_lock();
	strlcpy(info->obj_name, dma_fence_timeline_name(fence),
	    sizeof(info->obj_name));
	strlcpy(info->driver_name, dma_fence_driver_name(fence),
	    sizeof(info->driver_name));
	rcu_read_unlock();
	info->status = dma_fence_get_status(fence);
	if (info->status)
		info->timestamp_ns = ktime_to_ns(dma_fence_timestamp(fence));
}

static int
syncfile_ioctl(struct file *fp, u_long com, caddr_t data,
    struct ucred *cred, struct sysmsg *msg)
{
	struct dragonfly_sync_file *sf = fp->f_data;
	struct sync_file_info *info = (void *)data;
	struct dma_fence *head = sf->base.fence, *chain, *fence, *base;
	struct sync_fence_info entry, *out;
	struct dma_fence_array *array;
	uint64_t count = 0;
	unsigned int i;

	if (com != SYNC_IOC_FILE_INFO)
		return ENOTTY;
	if (info->flags || info->pad)
		return EINVAL;

	/* Check capacity before writing any entries to userspace. */
	dma_fence_chain_for_each(chain, head) {
		array = to_dma_fence_array(dma_fence_chain_contained(chain));
		count += array ? array->num_fences : 1;
	}
	if (count > UINT32_MAX)
		return EOVERFLOW;
	if (!info->num_fences) {
		info->status = dma_fence_get_status(head);
	} else {
		if (info->num_fences < count)
			return EINVAL;
		out = (void *)(uintptr_t)info->sync_fence_info;
		info->status = 1;
		/* Completed links may have dropped out since the count. */
		count = 0;
		dma_fence_chain_for_each(chain, head) {
			base = dma_fence_chain_contained(chain);
			dma_fence_array_for_each(fence, i, base) {
				if (count == info->num_fences) {
					dma_fence_put(chain);
					return EINVAL;
				}
				syncfile_fence_info(fence, &entry);
				if (info->status > 0)
					info->status = entry.status;
				if (copyout(&entry, &out[count], sizeof(entry))) {
					dma_fence_put(chain);
					return EFAULT;
				}
				++count;
			}
		}
	}
	info->num_fences = count;
	rcu_read_lock();
	ksnprintf(info->name, sizeof(info->name), "%s-%s%ju-%jd",
	    dma_fence_driver_name(head), dma_fence_timeline_name(head),
	    (uintmax_t)head->context, (intmax_t)head->seqno);
	rcu_read_unlock();
	return 0;
}

static int
syncfile_stat(struct file *fp, struct stat *st, struct ucred *cred)
{
	struct dragonfly_sync_file *sf = fp->f_data;

	return drm_anon_stat(fp, st, sf->inum, 0);
}

static int
syncfile_seek(struct file *fp, off_t offset, int whence, off_t *res)
{
	if (offset != 0 || (whence != SEEK_SET && whence != SEEK_END))
		return EINVAL;
	*res = 0;
	return 0;
}

static int
syncfile_close(struct file *fp)
{
	struct dragonfly_sync_file *sf = fp->f_data;

	fp->f_ops = &badfileops;
	fp->f_data = NULL;
	if (test_bit(0, &sf->flags))
		dma_fence_remove_callback(sf->base.fence, &sf->cb);
	dma_fence_put(sf->base.fence);
	kfree(sf);
	return 0;
}

static struct fileops syncfileops = {
	.fo_read	= badfo_readwrite,
	.fo_write	= badfo_readwrite,
	.fo_ioctl	= syncfile_ioctl,
	.fo_kqfilter	= syncfile_kqfilter,
	.fo_stat	= syncfile_stat,
	.fo_close	= syncfile_close,
	.fo_shutdown	= badfo_shutdown,
	.fo_seek	= syncfile_seek,
};

struct dma_fence *
sync_file_get_fence(int fd)
{
	struct file *fp;
	struct dragonfly_sync_file *sf;
	struct dma_fence *fence = NULL;

	fp = holdfp(curthread, fd, -1);
	if (fp == NULL)
		return NULL;

	if (fp->f_ops == &syncfileops) {
		sf = fp->f_data;
		fence = dma_fence_get(sf->base.fence);
	}
	dropfp(curthread, fd, fp);
	return fence;
}

struct sync_file *
sync_file_create(struct dma_fence *fence)
{
	struct dragonfly_sync_file *sf;
	struct file *fp;

	if (falloc(curthread->td_lwp, &fp, NULL) != 0)
		return NULL;
	sf = kmalloc(sizeof(*sf), M_DRM, M_WAITOK | M_ZERO);
	sf->base.file = fp;
	sf->inum = drm_anon_inum();
	sf->base.fence = dma_fence_get(fence);
	SLIST_INIT(&sf->kq);
	fp->f_data = sf;
	fp->f_flag = FREAD;
	fp->f_ops = &syncfileops;
	return &sf->base;
}
