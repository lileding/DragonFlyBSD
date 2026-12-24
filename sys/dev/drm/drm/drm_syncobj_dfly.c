/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

/*
 * DragonFly native file-descriptor export/import for DRM sync objects.
 */

#include <sys/file.h>
#include <sys/filedesc.h>

#include <linux/export.h>
#include <linux/file.h>

#include <drm/drm_anon.h>
#include <drm/drm_file.h>
#include <drm/drm_syncobj.h>

int drm_syncobj_dfly_fd_to_handle(struct drm_file *file_private,
    int fd, u32 *handle);

/* An opaque syncobj fd shares the object, not a snapshot of its fence. */
static int
drm_syncobj_file_close(struct file *fp)
{
	struct drm_syncobj *syncobj = fp->private_data;

	fp->private_data = NULL;
	fp->f_ops = &badfileops;
	drm_syncobj_put(syncobj);
	return 0;
}

static int
drm_syncobj_file_stat(struct file *fp, struct stat *st, struct ucred *cred)
{
	struct drm_syncobj *syncobj = fp->private_data;

	return drm_anon_stat(fp, st, syncobj->inum, 0);
}

static struct fileops drm_syncobj_file_fops = {
	.fo_read = badfo_readwrite,
	.fo_write = badfo_readwrite,
	.fo_ioctl = badfo_ioctl,
	.fo_kqfilter = badfo_kqfilter,
	.fo_stat = drm_syncobj_file_stat,
	.fo_close = drm_syncobj_file_close,
	.fo_shutdown = badfo_shutdown,
	.fo_seek = badfo_seek,
};

int
drm_syncobj_get_fd(struct drm_syncobj *syncobj, int *p_fd)
{
	struct file *fp;
	int error, fd;

	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0)
		return fd;

	error = falloc(curthread->td_lwp, &fp, NULL);
	if (error) {
		put_unused_fd(fd);
		return -error;
	}

	drm_syncobj_get(syncobj);
	fp->private_data = syncobj;
	fp->f_flag = FREAD;
	fp->f_ops = &drm_syncobj_file_fops;
	fd_install(fd, fp);
	*p_fd = fd;
	return 0;
}
EXPORT_SYMBOL(drm_syncobj_get_fd);

int
drm_syncobj_dfly_fd_to_handle(struct drm_file *file_private,
    int fd, u32 *handle)
{
	struct file *fp;
	int ret = -EINVAL;

	fp = holdfp(curthread, fd, -1);
	if (fp == NULL)
		return -EINVAL;

	/* Hold the file until the new handle has its own reference. */
	if (fp->f_ops == &drm_syncobj_file_fops)
		ret = drm_syncobj_get_handle(file_private, fp->private_data,
					     handle);
	dropfp(curthread, fd, fp);
	return ret;
}
