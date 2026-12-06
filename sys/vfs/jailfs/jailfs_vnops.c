/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * DragonFly jailfs: vnode operations.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/jailns.h>
#include <sys/fcntl.h>
#include <sys/mount.h>
#include <sys/namecache.h>
#include <sys/vnode.h>

#include "jailfs.h"

static int
jailfs_vop_open(struct vop_open_args *ap)
{
	struct vnode *vp = ap->a_vp;
	int error;

	if (vp->v_type == VREG && (ap->a_mode & (FWRITE | O_TRUNC)) != 0 &&
	    jailfs_entry_is_readonly(vp->v_data))
		return (EROFS);
	error = vop_stdopen(ap);
	if (error != 0)
		return (error);
	if (vp->v_type == VREG && ap->a_fpp != NULL && *ap->a_fpp != NULL)
		error = jailfs_entry_open(vp->v_data, *ap->a_fpp);
	return (error);
}

static int
jailfs_vop_close(struct vop_close_args *ap)
{
	struct vnode *vp = ap->a_vp;
	int store_error = 0, close_error;

	if (vp->v_type == VREG && ap->a_fp != NULL && vp->v_data != NULL)
		store_error = jailfs_entry_close(vp->v_data, vp, ap->a_fp);
	close_error = vop_stdclose(ap);
	return (store_error != 0 ? store_error : close_error);
}

static int
jailfs_vop_read(struct vop_read_args *ap)
{
	if (ap->a_vp->v_type == VDIR)
		return (EISDIR);
	return (jailfs_entry_read(ap->a_vp->v_data, ap->a_uio, ap->a_fp));
}

static int
jailfs_vop_write(struct vop_write_args *ap)
{
	if (ap->a_vp->v_type == VDIR)
		return (EISDIR);
	return (jailfs_entry_write(ap->a_vp->v_data, ap->a_uio,
	    ap->a_ioflag, ap->a_fp));
}

static int
jailfs_vop_access(struct vop_access_args *ap)
{
	struct jailns_attr attr;

	if ((ap->a_mode & VWRITE) != 0 &&
	    jailfs_entry_is_readonly(ap->a_vp->v_data))
		return (EROFS);
	jailfs_entry_getattr(ap->a_vp->v_data, &attr);
	return (vop_helper_access(ap, attr.uid, attr.gid, attr.mode, 0));
}

static int
jailfs_vop_getattr(struct vop_getattr_args *ap)
{
	struct vnode *vp = ap->a_vp;
	struct vattr *vap = ap->a_vap;
	struct jailns_attr attr;

	jailfs_entry_getattr(vp->v_data, &attr);
	VATTR_NULL(vap);
	vap->va_type = vp->v_type;
	vap->va_mode = attr.mode;
	vap->va_nlink = vp->v_type == VDIR ? 2 : 1;
	vap->va_uid = attr.uid;
	vap->va_gid = attr.gid;
	vap->va_fsid = vp->v_mount->mnt_stat.f_fsid.val[0];
	vap->va_fileid = jailfs_entry_inode(vp->v_data);
	vap->va_size = 0;
	vap->va_blocksize = PAGE_SIZE;
	vap->va_bytes = 0;
	vap->va_flags = 0;
	vap->va_gen = 0;
	vap->va_filerev = 0;
	return (0);
}

static int
jailfs_vop_setattr(struct vop_setattr_args *ap)
{
	struct vnode *vp = ap->a_vp;
	struct vattr *vap = ap->a_vap;
	int error;

	if (vap->va_flags != VNOVAL)
		return (EOPNOTSUPP);
	if (vap->va_uid != (uid_t)VNOVAL ||
	    vap->va_gid != (gid_t)VNOVAL ||
	    vap->va_mode != (mode_t)VNOVAL) {
		error = jailfs_entry_setattr(vp->v_data, vp, vap->va_uid,
		    vap->va_gid, vap->va_mode, ap->a_cred);
		if (error != 0)
			return (error);
	}
	if (vap->va_size != (u_quad_t)VNOVAL) {
		if (vp->v_type == VDIR)
			return (EISDIR);
		if (vap->va_size != 0)
			return (EINVAL);
		error = jailfs_entry_truncate(vp->v_data, ap->a_fp);
		if (error != 0)
			return (error);
	}
	return (0);
}

static int
jailfs_vop_kqfilter(struct vop_kqfilter_args *ap)
{
	struct vnode *vp = ap->a_vp;
	struct jailfs_entry *entry;
	int error;

	error = vn_lock(vp, LK_SHARED | LK_RETRY | LK_FAILRECLAIM);
	if (error != 0)
		return (EOPNOTSUPP);
	entry = vp->v_data;
	if (entry == NULL || vp->v_type != VREG) {
		vn_unlock(vp);
		return (EOPNOTSUPP);
	}
	error = jailfs_entry_kqfilter(entry, ap->a_kn);
	vn_unlock(vp);
	return (error);
}

static int
jailfs_vop_readdir(struct vop_readdir_args *ap)
{
	int eof, error;

	if (ap->a_vp->v_type != VDIR)
		return (ENOTDIR);
	if (ap->a_ncookies != NULL) {
		*ap->a_ncookies = 0;
		*ap->a_cookies = NULL;
	}
	error = jailfs_entry_readdir(ap->a_vp->v_data, ap->a_uio, &eof);
	if (ap->a_eofflag != NULL)
		*ap->a_eofflag = eof;
	return (error);
}

static int
jailfs_vop_nresolve(struct vop_nresolve_args *ap)
{
	return (jailfs_entry_resolve(ap->a_dvp->v_data, ap->a_nch));
}

static int
jailfs_vop_nmkdir(struct vop_nmkdir_args *ap)
{
	struct nchandle *nch = ap->a_nch;
	struct vnode *vp;
	int error;

	if (ap->a_vap->va_type != VDIR)
		return (EINVAL);
	error = jailfs_entry_mkdir(ap->a_dvp->v_data, nch->ncp->nc_name,
	    nch->ncp->nc_nlen, ap->a_dvp, ap->a_vap->va_mode, ap->a_cred, &vp);
	if (error != 0)
		return (error);
	error = vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
	if (error != 0) {
		vrele(vp);
		return (error);
	}
	cache_setunresolved(nch);
	cache_setvp(nch, vp);
	*ap->a_vpp = vp;
	return (0);
}

static int
jailfs_vop_nrmdir(struct vop_nrmdir_args *ap)
{
	return (jailfs_entry_rmdir(ap->a_dvp->v_data, ap->a_nch));
}

static int
jailfs_vop_ncreate(struct vop_ncreate_args *ap)
{
	struct nchandle *nch = ap->a_nch;
	struct vnode *vp;
	int error;

	if (ap->a_vap->va_type != VREG)
		return (EINVAL);
	error = jailfs_entry_create(ap->a_dvp->v_data, nch->ncp->nc_name,
	    nch->ncp->nc_nlen, ap->a_cred, &vp);
	if (error != 0)
		return (error);
	error = vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
	if (error != 0) {
		vrele(vp);
		return (error);
	}
	cache_setunresolved(nch);
	cache_setvp(nch, vp);
	*ap->a_vpp = vp;
	return (0);
}

static int
jailfs_vop_nremove(struct vop_nremove_args *ap)
{
	return (jailfs_entry_remove(ap->a_dvp->v_data, ap->a_nch, ap->a_cred));
}

static int
jailfs_vop_nlookupdotdot(struct vop_nlookupdotdot_args *ap)
{
	return (jailfs_entry_lookup_parent(ap->a_dvp->v_data, ap->a_vpp));
}

static int
jailfs_vop_inactive(struct vop_inactive_args *ap)
{
	struct vnode *vp = ap->a_vp;

	if (vp->v_data != NULL && jailfs_entry_is_dead(vp->v_data))
		vrecycle(vp);
	return (0);
}

static int
jailfs_vop_reclaim(struct vop_reclaim_args *ap)
{
	struct vnode *vp = ap->a_vp;
	void *data = vp->v_data;

	vp->v_data = NULL;
	if (data != NULL)
		jailfs_entry_reclaim(data, vp);
	return (0);
}

struct vop_ops jailfs_vnode_vops = {
	.vop_default =		vop_defaultop,
	.vop_access =		jailfs_vop_access,
	.vop_close =		jailfs_vop_close,
	.vop_getattr =		jailfs_vop_getattr,
	.vop_inactive =		jailfs_vop_inactive,
	.vop_kqfilter =		jailfs_vop_kqfilter,
	.vop_ncreate =		jailfs_vop_ncreate,
	.vop_nlink =		(void *)vop_eopnotsupp,
	.vop_nlookupdotdot =	jailfs_vop_nlookupdotdot,
	.vop_nmkdir =		jailfs_vop_nmkdir,
	.vop_nmknod =		(void *)vop_eopnotsupp,
	.vop_nremove =		jailfs_vop_nremove,
	.vop_nrename =		(void *)vop_eopnotsupp,
	.vop_nresolve =		jailfs_vop_nresolve,
	.vop_nrmdir =		jailfs_vop_nrmdir,
	.vop_nsymlink =		(void *)vop_eopnotsupp,
	.vop_nwhiteout =	(void *)vop_eopnotsupp,
	.vop_open =		jailfs_vop_open,
	.vop_pathconf =		vop_stdpathconf,
	.vop_read =		jailfs_vop_read,
	.vop_readdir =		jailfs_vop_readdir,
	.vop_reclaim =		jailfs_vop_reclaim,
	.vop_setattr =		jailfs_vop_setattr,
	.vop_write =		jailfs_vop_write,
};
