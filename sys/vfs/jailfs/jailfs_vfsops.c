/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * DragonFly jailfs: filesystem mount and unmount operations.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/jailns.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mount.h>
#include <sys/namecache.h>
#include <sys/vnode.h>

#include "jailfs.h"

MALLOC_DEFINE(M_JAILFS, "jailfs", "Jail management filesystem");

static int jailfs_init(struct vfsconf *);
static int jailfs_uninit(struct vfsconf *);
static int jailfs_mount(struct mount *, char *, caddr_t, struct ucred *);
static int jailfs_unmount(struct mount *, int);
static int jailfs_root(struct mount *, struct vnode **);
static int jailfs_statfs(struct mount *, struct statfs *, struct ucred *);
static void jailfs_ncpgen_set(struct mount *, struct namecache *);
static int jailfs_ncpgen_test(struct mount *, struct namecache *);

static int
jailfs_mount(struct mount *mp, char *path, caddr_t data, struct ucred *cred)
{
	struct jailfs_mount_info info;
	struct jailfs_mount *kmp;
	struct jail_ns *view_root;
	char *source;
	size_t len, size;
	int error;

	if (mp->mnt_flag & MNT_UPDATE)
		return (EOPNOTSUPP);

	source = kmalloc(MAXPATHLEN, M_JAILFS, M_WAITOK);
	if (data != NULL) {
		error = copyin(data, &info, sizeof(info));
		if (error != 0) {
			kfree(source, M_JAILFS);
			return (error);
		}
		if (info.source != NULL) {
			error = copyinstr(info.source, source, MAXPATHLEN,
			    &size);
			if (error != 0) {
				kfree(source, M_JAILFS);
				return (error);
			}
		} else {
			strlcpy(source, "/", MAXPATHLEN);
		}
	} else {
		strlcpy(source, "/", MAXPATHLEN);
	}

	error = jailns_lookup_and_pin(source, &view_root);
	if (error != 0) {
		kfree(source, M_JAILFS);
		return (error);
	}

	kmp = kmalloc(sizeof(*kmp), M_JAILFS, M_WAITOK | M_ZERO);
	kmp->mount = mp;
	kmp->view_root = view_root;

	mp->mnt_flag |= MNT_LOCAL;
	mp->mnt_kern_flag |= MNTK_NOSTKMNT | MNTK_NOWXOK | MNTK_ALL_MPSAFE;
	mp->mnt_data = (qaddr_t)kmp;
	vfs_getnewfsid(mp);

	/*
	 * Report "jailfs" or "jailfs:/path".  A plain path would be taken
	 * for a mount point, "/" for the root file system, by mount(8).
	 */
	bzero(mp->mnt_stat.f_mntfromname, sizeof(mp->mnt_stat.f_mntfromname));
	len = strlcpy(mp->mnt_stat.f_mntfromname, "jailfs",
	    sizeof(mp->mnt_stat.f_mntfromname));
	if (!jailns_is_root(view_root)) {
		mp->mnt_stat.f_mntfromname[len++] = ':';
		if (jailns_relpath(view_root, jailns_root(),
		    mp->mnt_stat.f_mntfromname + len,
		    sizeof(mp->mnt_stat.f_mntfromname) - len) != 0) {
			strlcpy(mp->mnt_stat.f_mntfromname + len, "/...",
			    sizeof(mp->mnt_stat.f_mntfromname) - len);
		}
	}
	kfree(source, M_JAILFS);
	bzero(mp->mnt_stat.f_mntonname, sizeof(mp->mnt_stat.f_mntonname));
	error = copyinstr(path, mp->mnt_stat.f_mntonname,
	    sizeof(mp->mnt_stat.f_mntonname) - 1, &size);
	if (error != 0)
		goto fail;

	vfs_add_vnodeops(mp, &jailfs_vnode_vops, &mp->mnt_vn_norm_ops);
	error = jailfs_view_attach(kmp);
	if (error != 0) {
		vfs_rm_vnodeops(mp, &jailfs_vnode_vops, &mp->mnt_vn_norm_ops);
		goto fail;
	}
	return (jailfs_statfs(mp, &mp->mnt_stat, cred));

fail:
	mp->mnt_data = NULL;
	jailns_unpin(kmp->view_root);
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
	jailfs_view_detach(kmp);
	jailns_unpin(kmp->view_root);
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

static void
jailfs_ncpgen_set(struct mount *mp, struct namecache *ncp)
{
	ncp->nc_namecache_gen = mp->mnt_namecache_gen;
}

static int
jailfs_ncpgen_test(struct mount *mp, struct namecache *ncp)
{
	return (ncp->nc_namecache_gen != mp->mnt_namecache_gen);
}

static int
jailfs_init(struct vfsconf *vfsp)
{
	(void)vfsp;
	jailns_set_evict_hook(jailfs_ns_evicted);
	jailns_set_appear_hook(jailfs_ns_appeared);
	jailns_set_path_hook(jailfs_resolve_ns_path);
	return (0);
}

static int
jailfs_uninit(struct vfsconf *vfsp)
{
	(void)vfsp;
	jailns_set_path_hook(NULL);
	jailns_set_appear_hook(NULL);
	jailns_set_evict_hook(NULL);
	return (0);
}

static struct vfsops jailfs_vfsops = {
	.vfs_init = jailfs_init,
	.vfs_uninit = jailfs_uninit,
	.vfs_mount = jailfs_mount,
	.vfs_unmount = jailfs_unmount,
	.vfs_root = jailfs_root,
	.vfs_statfs = jailfs_statfs,
	.vfs_ncpgen_set = jailfs_ncpgen_set,
	.vfs_ncpgen_test = jailfs_ncpgen_test,
};

VFS_SET(jailfs_vfsops, jailfs, VFCF_SYNTHETIC | VFCF_MPSAFE);
MODULE_VERSION(jailfs, 1);
