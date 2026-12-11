/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * VFS mount rename-lock helpers for jailns visibility checks.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/jailns.h>
#include <sys/filedesc.h>
#include <sys/kern_syscall.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mount.h>
#include <sys/namecache.h>
#include <sys/proc.h>
#include <sys/spinlock2.h>
#include <sys/vnode.h>

void
jailns_vis_renlocks_init(struct jailns_vis_renlocks *rl)
{
	rl->ents = rl->stack;
	rl->count = 0;
	rl->cap = JAILNS_VIS_STACK_RENLOCKS;
	rl->locked = 0;
}

void
jailns_vis_renlocks_release(struct jailns_vis_renlocks *rl)
{
	int i;

	for (i = rl->locked - 1; i >= 0; --i)
		lockmgr(&rl->ents[i].mp->mnt_renlock, LK_RELEASE);
	for (i = rl->count - 1; i >= 0; --i)
		mount_drop(rl->ents[i].mp);
	if (rl->ents != rl->stack && rl->ents != NULL)
		kfree(rl->ents, M_TEMP);
	jailns_vis_renlocks_init(rl);
}

static void
jailns_vis_renlocks_append(struct jailns_vis_renlocks *rl, struct mount *mp,
    bool excl, bool already_held)
{
	struct jailns_vis_renlock_ent *new_ents;
	int i, new_cap;

	for (i = 0; i < rl->count; ++i) {
		if (rl->ents[i].mp == mp) {
			if (excl)
				rl->ents[i].excl = true;
			if (already_held)
				mount_drop(mp);
			return;
		}
	}
	if (rl->count == rl->cap) {
		new_cap = rl->cap * 2;
		new_ents = kmalloc(sizeof(*new_ents) * new_cap, M_TEMP,
		    M_WAITOK);
		bcopy(rl->ents, new_ents, sizeof(*new_ents) * rl->count);
		if (rl->ents != rl->stack)
			kfree(rl->ents, M_TEMP);
		rl->ents = new_ents;
		rl->cap = new_cap;
	}
	if (!already_held)
		mount_hold(mp);
	rl->ents[rl->count].mp = mp;
	rl->ents[rl->count].excl = excl;
	rl->count++;
}

static void
jailns_vis_renlocks_lock_all(struct jailns_vis_renlocks *rl)
{
	struct jailns_vis_renlock_ent tmp;
	int i, j;

	/* Lock in ascending mount-pointer order to prevent AB-BA deadlocks. */
	for (i = 1; i < rl->count; ++i) {
		tmp = rl->ents[i];
		for (j = i - 1; j >= 0 &&
		    (uintptr_t)rl->ents[j].mp > (uintptr_t)tmp.mp; --j) {
			rl->ents[j + 1] = rl->ents[j];
		}
		rl->ents[j + 1] = tmp;
	}
	for (i = 0; i < rl->count; ++i) {
		lockmgr(&rl->ents[i].mp->mnt_renlock,
		    rl->ents[i].excl ? LK_EXCLUSIVE : LK_SHARED);
		rl->locked = i + 1;
	}
}

static int
jailns_vis_mount_backing(struct mount *mp, struct mount **bmp)
{
	struct vnode *rvp = NULL;
	struct mount *b;

	*bmp = NULL;
	if (VFS_ROOT(mp, &rvp) != 0)
		return (ENOENT);
	b = rvp->v_mount;
	if (b != NULL && b != mp)
		mount_hold(b);
	else
		b = NULL;
	vput(rvp);
	*bmp = b;
	return (0);
}

/*
 * Serialize directory renames on mp, its backing filesystem (for nullfs),
 * and every enclosing mount (plus each enclosing mount's backing filesystem)
 * up to rootnch in global pointer order so visibility path resolution and
 * the subsequent commit observe a stable directory topology.
 */
int
jailns_vis_renlocks_acquire(struct mount *mp, struct mount *backing_mp,
    struct nchandle *rootnch, bool excl, struct jailns_vis_renlocks *rl)
{
	struct mount *cur, *next, *enc_backing;
	int i, nchain, error;

	jailns_vis_renlocks_init(rl);
	if (mp == NULL)
		return (ENOENT);

	cur = mp;
	jailns_vis_renlocks_append(rl, cur, excl, false);
	while (cur != rootnch->mount) {
		if (vfs_busy(cur, LK_NOWAIT) != 0) {
			error = ENOENT;
			goto fail;
		}
		next = cur->mnt_ncmounton.mount;
		if (next == NULL || next == cur) {
			vfs_unbusy(cur);
			error = ENOENT;
			goto fail;
		}
		mount_hold(next);
		vfs_unbusy(cur);
		for (i = 0; i < rl->count; ++i) {
			if (rl->ents[i].mp == next) {
				mount_drop(next);
				error = ELOOP;
				goto fail;
			}
		}
		jailns_vis_renlocks_append(rl, next, false, true);
		cur = next;
	}
	nchain = rl->count;
	for (i = 1; i < nchain; ++i) {
		cur = rl->ents[i].mp;
		if (vfs_busy(cur, LK_NOWAIT) != 0) {
			error = ENOENT;
			goto fail;
		}
		error = jailns_vis_mount_backing(cur, &enc_backing);
		vfs_unbusy(cur);
		if (error != 0)
			goto fail;
		if (enc_backing != NULL)
			jailns_vis_renlocks_append(rl, enc_backing, false,
			    true);
	}
	if (backing_mp != NULL && backing_mp != mp)
		jailns_vis_renlocks_append(rl, backing_mp, excl, false);
	jailns_vis_renlocks_lock_all(rl);
	return (0);
fail:
	jailns_vis_renlocks_release(rl);
	return (error);
}

void
jailns_vis_renlocks_acquire_pair(struct mount *mp1, struct mount *mp2,
    struct jailns_vis_renlocks *rl)
{
	jailns_vis_renlocks_init(rl);
	jailns_vis_renlocks_append(rl, mp1, true, false);
	jailns_vis_renlocks_append(rl, mp2, true, false);
	jailns_vis_renlocks_lock_all(rl);
}

int
jailns_vis_vnode_backing_mount(struct vnode *vp, struct mount **mpp)
{
	struct mount *mp;

	*mpp = NULL;
	if (vn_lock(vp, LK_SHARED | LK_FAILRECLAIM) != 0)
		return (ENOENT);
	mp = vp->v_mount;
	if (mp != NULL)
		mount_hold(mp);
	vn_unlock(vp);
	*mpp = mp;
	return (0);
}

int
jailns_fd_root_prep(struct nchandle *root, struct ucred *cred, bool set_cdir,
    struct jailns_fd_root *fr)
{
	struct vnode *vp;
	int error;

	bzero(fr, sizeof(*fr));
	error = kern_chroot_getvp(root, cred, &vp);
	if (error != 0)
		return (error);
	fr->rdir = vp;
	fr->jdir = vp;
	vref(vp);
	cache_copy(root, &fr->nrdir);
	cache_copy(root, &fr->njdir);
	if (set_cdir) {
		fr->cdir = vp;
		vref(vp);
		cache_copy(root, &fr->ncdir);
	}
	return (0);
}

void
jailns_fd_root_swap_locked(struct proc *p, struct jailns_fd_root *newfr,
    struct jailns_fd_root *oldfr)
{
	struct filedesc *fdp = p->p_fd;

	bzero(oldfr, sizeof(*oldfr));
	spin_lock(&fdp->fd_spin);
	oldfr->rdir = fdp->fd_rdir;
	oldfr->nrdir = fdp->fd_nrdir;
	fdp->fd_rdir = newfr->rdir;
	fdp->fd_nrdir = newfr->nrdir;
	newfr->rdir = NULL;
	bzero(&newfr->nrdir, sizeof(newfr->nrdir));

	oldfr->jdir = fdp->fd_jdir;
	oldfr->njdir = fdp->fd_njdir;
	fdp->fd_jdir = newfr->jdir;
	fdp->fd_njdir = newfr->njdir;
	newfr->jdir = NULL;
	bzero(&newfr->njdir, sizeof(newfr->njdir));

	if (newfr->cdir != NULL) {
		oldfr->cdir = fdp->fd_cdir;
		oldfr->ncdir = fdp->fd_ncdir;
		fdp->fd_cdir = newfr->cdir;
		fdp->fd_ncdir = newfr->ncdir;
		newfr->cdir = NULL;
		bzero(&newfr->ncdir, sizeof(newfr->ncdir));
	}
	spin_unlock(&fdp->fd_spin);
	if ((p->p_flags & P_DIDCHROOT) == 0) {
		p->p_flags |= P_DIDCHROOT;
		if (p->p_depth <= 65535 - 32)
			p->p_depth += 32;
	}
}

void
jailns_fd_root_drop(struct jailns_fd_root *fr)
{
	if (fr->nrdir.ncp != NULL)
		cache_drop(&fr->nrdir);
	if (fr->njdir.ncp != NULL)
		cache_drop(&fr->njdir);
	if (fr->ncdir.ncp != NULL)
		cache_drop(&fr->ncdir);
	if (fr->rdir != NULL)
		vrele(fr->rdir);
	if (fr->jdir != NULL)
		vrele(fr->jdir);
	if (fr->cdir != NULL)
		vrele(fr->cdir);
}
