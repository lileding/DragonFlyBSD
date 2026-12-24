/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

#ifndef _DRM_ANON_H_
#define _DRM_ANON_H_

#include <sys/param.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/thread2.h>

/* Share the anonymous inode space with pipes and sockets. */
static inline ino_t
drm_anon_inum(void)
{
	globaldata_t gd;
	ino_t inum;

	crit_enter();
	gd = mycpu;
	inum = gd->gd_anoninum++ * ncpus + gd->gd_cpuid + 2;
	crit_exit();
	return inum;
}

static inline int
drm_anon_stat(struct file *fp, struct stat *st, ino_t inum, size_t size)
{
	memset(st, 0, sizeof(*st));
	st->st_ino = inum;
	st->st_mode = S_IRUSR | S_IWUSR;
	st->st_uid = fp->f_cred->cr_uid;
	st->st_gid = fp->f_cred->cr_gid;
	st->st_size = size;
	st->st_blksize = PAGE_SIZE;
	st->st_blocks = howmany(size, DEV_BSIZE);
	return 0;
}

#endif
