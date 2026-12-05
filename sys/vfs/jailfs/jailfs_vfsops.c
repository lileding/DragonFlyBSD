/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * DragonFly jailfs: filesystem mount and unmount operations.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mount.h>
#include <sys/vnode.h>

#include "jailfs.h"

MALLOC_DEFINE(M_JAILFS, "jailfs", "Jail management filesystem");

static int jailfs_mount(struct mount *, char *, caddr_t, struct ucred *);
static int jailfs_unmount(struct mount *, int);
static int jailfs_root(struct mount *, struct vnode **);
static int jailfs_statfs(struct mount *, struct statfs *, struct ucred *);

static int
jailfs_mount(struct mount *mp, char *path, caddr_t data, struct ucred *cred)
{
	struct jailfs_mount *kmp;
	struct vnode *vp;
	size_t size;
	int error;

	(void)data;
	if (mp->mnt_flag & MNT_UPDATE)
		return (EOPNOTSUPP);

	kmp = kmalloc(sizeof(*kmp), M_JAILFS, M_WAITOK | M_ZERO);
	kmp->mount = mp;

	mp->mnt_flag |= MNT_LOCAL;
	mp->mnt_kern_flag |= MNTK_NOSTKMNT | MNTK_ALL_MPSAFE;
	mp->mnt_data = (qaddr_t)kmp;
	vfs_getnewfsid(mp);

	bzero(mp->mnt_stat.f_mntfromname, sizeof(mp->mnt_stat.f_mntfromname));
	strlcpy(mp->mnt_stat.f_mntfromname, "/",
	    sizeof(mp->mnt_stat.f_mntfromname));
	bzero(mp->mnt_stat.f_mntonname, sizeof(mp->mnt_stat.f_mntonname));
	error = copyinstr(path, mp->mnt_stat.f_mntonname,
	    sizeof(mp->mnt_stat.f_mntonname) - 1, &size);
	if (error != 0)
		goto fail;

	vfs_add_vnodeops(mp, &jailfs_vnode_vops, &mp->mnt_vn_norm_ops);
	error = getnewvnode(VT_SYNTH, mp, &vp, 0, 0);
	if (error != 0) {
		vfs_rm_vnodeops(mp, &jailfs_vnode_vops, &mp->mnt_vn_norm_ops);
		goto fail;
	}
	vp->v_type = VDIR;
	vp->v_data = NULL;
	vsetflags(vp, VROOT);
	vx_downgrade(vp);
	vn_unlock(vp);
	kmp->root_vnode = vp;
	return (jailfs_statfs(mp, &mp->mnt_stat, cred));

fail:
	mp->mnt_data = NULL;
	kfree(kmp, M_JAILFS);
	return (error);
}

static int
jailfs_unmount(struct mount *mp, int mntflags)
{
	struct jailfs_mount *kmp = (struct jailfs_mount *)mp->mnt_data;
	int error;

	error = vflush(mp, 1, (mntflags & MNT_FORCE) ? FORCECLOSE : 0);
	if (error != 0)
		return (error);
	kmp->root_vnode = NULL;
	vfs_rm_vnodeops(mp, &jailfs_vnode_vops, &mp->mnt_vn_norm_ops);
	kfree(kmp, M_JAILFS);
	mp->mnt_data = NULL;
	return (0);
}

static int
jailfs_root(struct mount *mp, struct vnode **vpp)
{
	struct jailfs_mount *kmp = (struct jailfs_mount *)mp->mnt_data;
	struct vnode *vp = kmp->root_vnode;
	int error;

	if (vp == NULL)
		return (ENOENT);
	vhold(vp);
	error = vget(vp, LK_EXCLUSIVE | LK_RETRY);
	vdrop(vp);
	if (error != 0)
		return (error);
	*vpp = vp;
	return (0);
}

static int
jailfs_statfs(struct mount *mp, struct statfs *sbp, struct ucred *cred)
{
	(void)cred;
	sbp->f_bsize = PAGE_SIZE;
	sbp->f_iosize = PAGE_SIZE;
	sbp->f_blocks = 1;
	sbp->f_files = 1;
	if (sbp != &mp->mnt_stat) {
		sbp->f_type = mp->mnt_vfc->vfc_typenum;
		bcopy(&mp->mnt_stat.f_fsid, &sbp->f_fsid, sizeof(sbp->f_fsid));
		bcopy(mp->mnt_stat.f_mntfromname, sbp->f_mntfromname, MNAMELEN);
	}
	return (0);
}

static struct vfsops jailfs_vfsops = {
	.vfs_mount = jailfs_mount,
	.vfs_unmount = jailfs_unmount,
	.vfs_root = jailfs_root,
	.vfs_statfs = jailfs_statfs,
};

VFS_SET(jailfs_vfsops, jailfs, VFCF_SYNTHETIC | VFCF_MPSAFE);
MODULE_VERSION(jailfs, 1);
