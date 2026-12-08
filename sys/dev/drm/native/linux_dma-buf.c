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
#include <linux/dma-resv.h>
#include <linux/dma-fence.h>
#include <linux/export.h>
#include <linux/module.h>
#include <linux/seq_file.h>
#include <linux/poll.h>
#include <linux/mm.h>

struct fileops dmabuf_fileops;

static int
dmabuf_stat(struct file *fp, struct stat *sb, struct ucred *cred)
{
STUB();
	KASSERT(fp->f_type == DTYPE_DMABUF, ("fp is not DMABUF"));
	struct dma_buf *dmabuf = fp->private_data;

	memset(sb, 0, sizeof(*sb));
	sb->st_size = dmabuf->size;
	sb->st_mode = S_IFIFO;	/* XXX */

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
	kprintf("dmabuf_ioctl: com=%lu\n", com);
	return (EBADF);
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
	.fo_kqfilter	= badfo_kqfilter,
	.fo_stat	= dmabuf_stat,
	.fo_close	= dmabuf_close,
	.fo_seek	= dmabuf_seek,
};

struct dma_buf *
dma_buf_export(const struct dma_buf_export_info *exp_info)
{
	struct dma_buf *dmabuf;
	struct file *fp;

	falloc(curthread->td_lwp, &fp, NULL);
	if (fp == NULL)
		return ERR_PTR(-ENFILE);

	dmabuf = kmalloc(sizeof(struct dma_buf), M_DRM, M_WAITOK);
	fp->f_type = DTYPE_DMABUF;
	fp->f_ops = &dmabuf_fileops;
	fp->private_data = dmabuf;
	dmabuf->resv = exp_info->resv;
	dmabuf->priv = exp_info->priv;
	dmabuf->ops = exp_info->ops;
	dmabuf->size = exp_info->size;
	dmabuf->file = fp;

	return dmabuf;
}

int
dma_buf_fd(struct dma_buf *dmabuf, int flags)
{
	int fd, error;

	if (dmabuf == NULL)
		return -EINVAL;

	if (dmabuf->file == NULL)
		return -EINVAL;

	error = fdalloc(curproc, 0, &fd);
	if (error != 0)
		return -error;

	if (flags & O_CLOEXEC)
		curproc->p_fd->fd_files[fd].fileflags |= UF_EXCLOSE;

	/*
	 * fsetfd() installs the fp and adds a ref.  We must
	 * drop the ref we obtained from fdalloc() to finish up.
	 */
	fsetfd(curproc->p_fd, dmabuf->file, fd);
	fdrop(dmabuf->file);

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
