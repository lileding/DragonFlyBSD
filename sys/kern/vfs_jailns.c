/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * VFS mount rename-lock helpers for jailns visibility checks.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/jailns.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mount.h>
#include <sys/namecache.h>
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
