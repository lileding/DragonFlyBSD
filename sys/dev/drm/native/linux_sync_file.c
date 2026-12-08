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
#include <linux/sync_file.h>

static int
syncfile_stat(struct file *fp, struct stat *st, struct ucred *cred)
{
	memset(st, 0, sizeof(*st));
	st->st_mode = S_IFIFO;
	return 0;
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
	struct sync_file *sf = fp->f_data;

	fp->f_ops = &badfileops;
	fp->f_data = NULL;
	dma_fence_put(sf->fence);
	kfree(sf);
	return 0;
}

static struct fileops syncfileops = {
	.fo_read	= badfo_readwrite,
	.fo_write	= badfo_readwrite,
	.fo_ioctl	= badfo_ioctl,
	.fo_kqfilter	= badfo_kqfilter,
	.fo_stat	= syncfile_stat,
	.fo_close	= syncfile_close,
	.fo_shutdown	= badfo_shutdown,
	.fo_seek	= syncfile_seek,
};

struct dma_fence *
sync_file_get_fence(int fd)
{
	struct file *fp;
	struct sync_file *sf;
	struct dma_fence *fence = NULL;

	fp = holdfp(curthread, fd, -1);
	if (fp == NULL)
		return NULL;

	if (fp->f_ops == &syncfileops) {
		sf = fp->f_data;
		fence = dma_fence_get(sf->fence);
	}
	dropfp(curthread, fd, fp);
	return fence;
}

struct sync_file *
sync_file_create(struct dma_fence *fence)
{
	struct sync_file *sf;
	struct file *fp;

	if (falloc(curthread->td_lwp, &fp, NULL) != 0)
		return NULL;
	sf = kmalloc(sizeof(*sf), M_DRM, M_WAITOK);
	sf->file = fp;
	sf->fence = dma_fence_get(fence);
	fp->f_data = sf;
	fp->f_ops = &syncfileops;
	return sf;
}
