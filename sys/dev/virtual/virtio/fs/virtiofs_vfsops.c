/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/mount.h>
#include <sys/module.h>
#include <sys/statvfs.h>
#include <sys/vnode.h>

#include <dev/virtual/virtio/fs/virtio_fs.h>

static int
virtiofs_mount(struct mount *mp, char *mntpt, caddr_t data, struct ucred *cred)
{
	struct statfs *sbp = &mp->mnt_stat;
	struct virtiofs_mount_args args;
	struct vtfs_softc *sc = NULL;
	struct fuse_mount *fmp;
	char tag[VIRTIO_FS_TAG_LEN + 1];
	const char *src;
	int error;

	if (mp->mnt_flag & MNT_UPDATE) {
		if (!(mp->mnt_flag & MNT_RDONLY) ||
		    (mp->mnt_kern_flag & MNTK_WANTRDWR))
			return (0);
		error = fuse_vfs_sync(mp, MNT_WAIT);
		if (error)
			return (error);
		return (vflush(mp, 0, WRITECLOSE |
		    ((mp->mnt_flag & MNT_FORCE) ? FORCECLOSE : 0)));
	}

	bzero(tag, sizeof(tag));
	if (data != NULL) {
		error = copyin(data, &args, sizeof(args));
		if (error != 0)
			return (error);
		if (args.flags != 0 || args.tag == NULL)
			return (EINVAL);
		error = copyinstr(args.tag, tag, sizeof(tag), NULL);
		if (error != 0)
			return (error);

		bzero(sbp->f_mntonname, sizeof(sbp->f_mntonname));
		error = copyinstr(mntpt, sbp->f_mntonname,
		    sizeof(sbp->f_mntonname), NULL);
		if (error != 0)
			return (error);
	} else {
		src = sbp->f_mntfromname;
		if (strncmp(src, "virtiofs:", 9) == 0)
			src += 9;
		if (strlcpy(tag, src, sizeof(tag)) >= sizeof(tag))
			return (ENAMETOOLONG);
		if (sbp->f_mntonname[0] == '\0')
			strlcpy(sbp->f_mntonname, "/", sizeof(sbp->f_mntonname));
	}

	if (tag[0] == '\0')
		return (EINVAL);

	error = vtfs_acquire(tag, &sc);
	if (error != 0)
		return (error);

	fmp = fuse_mount_alloc(&vtfs_transport_ops, sc);

	bzero(sbp->f_mntfromname, sizeof(sbp->f_mntfromname));
	strlcpy(sbp->f_mntfromname, tag, sizeof(sbp->f_mntfromname));

	error = fuse_mount_common_init(mp, fmp, cred);
	if (error != 0) {
		vtfs_transport_ops.destroy(fmp);
		fuse_mount_free(fmp);
		return (error);
	}

	return (0);
}

static struct vfsops virtiofs_vfsops = {
	.vfs_flags = 0,
	.vfs_mount = virtiofs_mount,
	.vfs_unmount = fuse_mount_common_unmount,
	.vfs_sync = fuse_vfs_sync,
	.vfs_root = fuse_vfs_root,
	.vfs_statfs = fuse_vfs_statfs,
	.vfs_statvfs = fuse_vfs_statvfs,
};

VFS_SET(virtiofs_vfsops, virtiofs, VFCF_SYNTHETIC | VFCF_MPSAFE);
