/*
 * Copyright (c) 2019-2020 François Tigeot <ftigeot@wolfpond.org>
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice unmodified, this list of conditions, and the following
 *    disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/dma-buf.h>
#include <linux/file.h>
#include <linux/dma-resv.h>
#include <linux/dma-fence.h>
#include <linux/export.h>
#include <linux/module.h>
#include <linux/seq_file.h>
#include <linux/poll.h>
#include <linux/mm.h>
#include <uapi/linux/dma-buf.h>
#include <sys/event.h>
#include <sys/taskqueue.h>

struct fileops dmabuf_fileops;

/* Each knote follows one conflicting fence at a time. */
struct dmabuf_poll {
	struct klist kq;
	struct dma_fence *fence;
	struct dma_fence_cb cb;
	struct task task;
	struct taskqueue *tq;
};

static void
dmabuf_notify(void *arg, int pending)
{
	struct dmabuf_poll *p = arg;

	KNOTE(&p->kq, 0);
}

static void
dmabuf_signal(struct dma_fence *fence, struct dma_fence_cb *cb)
{
	struct dmabuf_poll *p = container_of(cb, struct dmabuf_poll, cb);

	/* The filter may acquire fence locks. Run it outside the callback. */
	taskqueue_enqueue(p->tq, &p->task);
}

static void
dmabuf_disarm(struct dmabuf_poll *p)
{
	if (p->fence) {
		dma_fence_remove_callback(p->fence, &p->cb);
		dma_fence_put(p->fence);
		p->fence = NULL;
	}
}

static void
dmabuf_detach(struct knote *kn)
{
	struct dmabuf_poll *p = (void *)kn->kn_hook;

	knote_remove(&p->kq, kn);
	dmabuf_disarm(p);
	taskqueue_drain(p->tq, &p->task);
	kfree(p);
}

static int
dmabuf_ready(struct knote *kn, long hint)
{
	struct dmabuf_poll *p = (void *)kn->kn_hook;
	struct dma_buf *buf = kn->kn_fp->private_data;
	struct dma_resv_iter cursor;
	struct dma_fence *fence;

	if (kn->kn_sfflags & NOTE_HUPONLY) {
		dmabuf_disarm(p);
		return 0;
	}

	/* Recheck the reservation on every poll, including cached knotes. */
	dma_resv_iter_begin(&cursor, buf->resv,
	    dma_resv_usage_rw(kn->kn_filter == EVFILT_WRITE));
	dma_resv_for_each_fence_unlocked(&cursor, fence) {
		if (fence == p->fence)
			break;
		dmabuf_disarm(p);
		/* If completion raced registration, continue to the next fence. */
		if (!dma_fence_add_callback(fence, &p->cb, dmabuf_signal)) {
			p->fence = dma_fence_get(fence);
			break;
		}
	}
	if (!fence)
		dmabuf_disarm(p);
	kn->kn_data = fence == NULL;
	dma_resv_iter_end(&cursor);
	return kn->kn_data;
}

static int
dmabuf_kqfilter(struct file *fp, struct knote *kn)
{
	static struct filterops ops = {
		FILTEROP_ISFD | FILTEROP_MPSAFE, NULL, dmabuf_detach, dmabuf_ready
	};
	struct dma_buf *buf = fp->private_data;
	struct dmabuf_poll *p;

	if (!buf->resv || (kn->kn_filter != EVFILT_READ &&
	    kn->kn_filter != EVFILT_WRITE))
		return EOPNOTSUPP;
	p = kmalloc(sizeof(*p), M_DRM, M_WAITOK | M_ZERO);
	p->tq = taskqueue_thread[mycpuid];
	TASK_INIT(&p->task, 0, dmabuf_notify, p);
	SLIST_INIT(&p->kq);
	kn->kn_fop = &ops;
	kn->kn_hook = (caddr_t)p;
	knote_insert(&p->kq, kn);
	return 0;
}

static int
dmabuf_stat(struct file *fp, struct stat *sb, struct ucred *cred)
{
	struct dma_buf *dmabuf = fp->private_data;

	KASSERT(fp->f_type == DTYPE_DMABUF, ("fp is not DMABUF"));
	memset(sb, 0, sizeof(*sb));
	sb->st_ino = dmabuf->inum;
	sb->st_mode = S_IRUSR | S_IWUSR;
	sb->st_uid = fp->f_cred->cr_uid;
	sb->st_gid = fp->f_cred->cr_gid;
	sb->st_size = dmabuf->size;
	sb->st_blksize = PAGE_SIZE;
	sb->st_blocks = howmany(dmabuf->size, DEV_BSIZE);

	return (0);
}

static int
dmabuf_close(struct file *fp)
{
	struct dma_buf *dmabuf;
	if (fp->f_ops != &dmabuf_fileops) {
		kprintf("dmabuf_close(): file->f_ops != &dmabuf_fileops\n");
		return EINVAL;
	}
	dmabuf = fp->private_data;
	fp->f_ops = &badfileops;
	fp->f_data = NULL;
	fp->private_data = NULL;
	dmabuf->ops->release(dmabuf);
	kfree(dmabuf);

	//kprintf("dmabuf_close(): success\n");
	return 0;
}

static int
dmabuf_ioctl(struct file *fp, u_long com, caddr_t data,
	    struct ucred *cred, struct sysmsg *msgv)
{
	struct dma_buf *buf = fp->private_data;
	enum dma_data_direction dir;
	uint64_t flags;
	long ret = 0;

	if (com != DMA_BUF_IOCTL_SYNC)
		return ENOTTY;
	flags = ((struct dma_buf_sync *)data)->flags;
	if (flags & ~DMA_BUF_SYNC_VALID_FLAGS_MASK)
		return EINVAL;

	switch (flags & DMA_BUF_SYNC_RW) {
	case DMA_BUF_SYNC_READ:
		dir = DMA_FROM_DEVICE;
		break;
	case DMA_BUF_SYNC_WRITE:
		dir = DMA_TO_DEVICE;
		break;
	case DMA_BUF_SYNC_RW:
		dir = DMA_BIDIRECTIONAL;
		break;
	default:
		return EINVAL;
	}

	if (flags & DMA_BUF_SYNC_END) {
		if (buf->ops->end_cpu_access)
			ret = buf->ops->end_cpu_access(buf, dir);
	} else {
		if (buf->ops->begin_cpu_access)
			ret = buf->ops->begin_cpu_access(buf, dir);
		/* Exporters may handle cache maintenance only. */
		if (!ret && buf->resv) {
			ret = dma_resv_wait_timeout(buf->resv,
			    dma_resv_usage_rw(dir != DMA_FROM_DEVICE),
			    true, MAX_SCHEDULE_TIMEOUT);
			if (ret >= 0)
				return ret ? 0 : ETIMEDOUT;
		}
	}
	return ret == -ERESTARTSYS ? ERESTART : -ret;
}

static int
dmabuf_seek(struct file *fp, off_t offset, int whence, off_t *res)
{
	KASSERT(fp->f_type == DTYPE_DMABUF, ("fp is not DMABUF"));
	struct dma_buf *dmabuf = fp->private_data;
	off_t newoff;

	if (offset != 0) {
		return EINVAL;
	}

	switch (whence) {
	case SEEK_SET:
		newoff = 0;
		break;
	case SEEK_END:
		newoff = dmabuf->size;
		break;
	default:
		return EINVAL;
	}
	spin_lock(&fp->f_spin);
	fp->f_offset = newoff;
	spin_unlock(&fp->f_spin);
	*res = newoff;
	return 0;

}

struct fileops dmabuf_fileops = {
	.fo_read	= badfo_readwrite,
	.fo_write	= badfo_readwrite,
	.fo_ioctl	= dmabuf_ioctl,
	.fo_kqfilter	= dmabuf_kqfilter,
	.fo_stat	= dmabuf_stat,
	.fo_close	= dmabuf_close,
	.fo_seek	= dmabuf_seek,
};

struct dma_buf *
dma_buf_export(const struct dma_buf_export_info *exp_info)
{
	struct dma_buf *dmabuf;
	struct file *fp;
	globaldata_t gd;

	falloc(curthread->td_lwp, &fp, NULL);
	if (fp == NULL)
		return ERR_PTR(-ENFILE);

	dmabuf = kmalloc(sizeof(struct dma_buf), M_DRM, M_WAITOK);
	fp->f_type = DTYPE_DMABUF;
	fp->f_flag = FFLAGS(exp_info->flags & O_ACCMODE);
	fp->f_ops = &dmabuf_fileops;
	fp->private_data = dmabuf;
	dmabuf->resv = exp_info->resv;
	dmabuf->priv = exp_info->priv;
	dmabuf->ops = exp_info->ops;
	dmabuf->size = exp_info->size;
	dmabuf->file = fp;
	/* Share the anonymous inode space with pipes and sockets. */
	crit_enter();
	gd = mycpu;
	dmabuf->inum = gd->gd_anoninum++ * ncpus + gd->gd_cpuid + 2;
	crit_exit();
	INIT_LIST_HEAD(&dmabuf->attachments);

	return dmabuf;
}

int
dma_buf_fd(struct dma_buf *dmabuf, int flags)
{
	int fd;

	if (!dmabuf || !dmabuf->file)
		return -EINVAL;
	fd = get_unused_fd_flags(flags);
	if (fd < 0)
		return fd;
	fd_install(fd, dmabuf->file);
	return fd;
}

struct dma_buf *
dma_buf_get(int fd)
{
	struct file *fp;
	struct dma_buf *dmabuf;

	if ((fp = holdfp(curthread, fd, -1)) == NULL)
		return ERR_PTR(-EBADF);

	if (fp->f_ops != &dmabuf_fileops) {
		kprintf("dma_buf_get(): file->f_ops != &dmabuf_fileops\n");
		dropfp(curthread, fd, fp);
		return ERR_PTR(-EBADF);
	}

	dmabuf = fp->private_data;
	fhold(fp);	/* for dma_buf_put() */
	dropfp(curthread, fd, fp);

	return dmabuf;
}

struct dma_buf_attachment *
dma_buf_attach(struct dma_buf *buf, struct device *dev)
{
	struct dma_buf_attachment *attach;
	int ret;

	if (!buf || !dev || !buf->resv)
		return ERR_PTR(-EINVAL);
	if (!buf->ops->map_dma_buf || !buf->ops->unmap_dma_buf)
		return ERR_PTR(-EOPNOTSUPP);

	attach = kzalloc(sizeof(*attach), GFP_KERNEL);
	if (!attach)
		return ERR_PTR(-ENOMEM);
	attach->dmabuf = buf;
	attach->dev = dev;
	if (buf->ops->attach) {
		ret = buf->ops->attach(buf, attach);
		if (ret) {
			kfree(attach);
			return ERR_PTR(ret);
		}
	}
	return attach;
}

void
dma_buf_detach(struct dma_buf *buf, struct dma_buf_attachment *attach)
{
	if (buf->ops->detach)
		buf->ops->detach(buf, attach);
	kfree(attach);
}

struct sg_table *
dma_buf_map_attachment(struct dma_buf_attachment *attach,
    enum dma_data_direction dir)
{
	struct sg_table *sgt;

	if (!attach || !attach->dmabuf || dir == DMA_NONE)
		return ERR_PTR(-EINVAL);
	sgt = attach->dmabuf->ops->map_dma_buf(attach, dir);
	return sgt ? sgt : ERR_PTR(-ENOMEM);
}

void
dma_buf_unmap_attachment(struct dma_buf_attachment *attach,
    struct sg_table *sgt, enum dma_data_direction dir)
{
	attach->dmabuf->ops->unmap_dma_buf(attach, sgt, dir);
}

struct sg_table *
dma_buf_map_attachment_unlocked(struct dma_buf_attachment *attach,
    enum dma_data_direction dir)
{
	struct dma_resv *resv = attach->dmabuf->resv;
	struct sg_table *sgt;
	int ret;

	ret = dma_resv_lock(resv, NULL);
	if (ret)
		return ERR_PTR(ret);
	sgt = dma_buf_map_attachment(attach, dir);
	dma_resv_unlock(resv);
	return sgt;
}

void
dma_buf_unmap_attachment_unlocked(struct dma_buf_attachment *attach,
    struct sg_table *sgt, enum dma_data_direction dir)
{
	struct dma_resv *resv = attach->dmabuf->resv;

	/* No acquire context and no interruptible wait during teardown. */
	dma_resv_lock(resv, NULL);
	dma_buf_unmap_attachment(attach, sgt, dir);
	dma_resv_unlock(resv);
}
