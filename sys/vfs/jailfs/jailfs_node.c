/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * DragonFly jailfs: per-mount views, unified vnode cache, and open state.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/jailns.h>
#include <sys/dirent.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mount.h>
#include <sys/namecache.h>
#include <sys/spinlock2.h>
#include <sys/tree.h>
#include <sys/uio.h>
#include <sys/vnode.h>

#include <machine/atomic.h>


#include "jailfs.h"

#define JAILFS_ROOT_INODE	2
#define JAILFS_SLOT_DIR		0
#define JAILFS_SLOT_ALL		(-1)
#define JAILFS_CTRL_SLOT(idx)	((u_int)((idx) + 1))
#define JAILFS_SLOT_CTRL(slot)	((u_int)((slot) - 1))
#define JAILFS_SLOT_COUNT	(1 + JAILFS_CTRL_COUNT)
#define JAILFS_ENTRY_CTRLS	2
#define JAILFS_ENTRY_CHILDREN	(JAILFS_ENTRY_CTRLS + JAILFS_CTRL_COUNT)
#define JAILFS_READDIR_BATCH	16

struct jailfs_entry {
	RB_ENTRY(jailfs_entry)	 entry;
	struct jailfs_mount	*mount;
	struct jail_ns		*ns;		/* held */
	uint64_t		 ns_id;
	u_int			 slot;		/* 0: dir */
	struct vnode		*vnode;		/* entry_spin */
};

struct jailfs_held {
	struct vnode		*vnode;
	struct jailfs_mount	*mount;
	bool			 dir;
};

struct jailfs_dirent {
	ino_t			 inode;
	uint8_t			 type;
	uint8_t			 namelen;
	off_t			 next_offset;
	char			 name[NAME_MAX + 1];
};

static struct lock jailfs_mounts_lock =
    LOCK_INITIALIZER("jailfsmnt", 0, 0);
static LIST_HEAD(, jailfs_mount) jailfs_mounts =
    LIST_HEAD_INITIALIZER(jailfs_mounts);

static int
jailfs_entry_compare(struct jailfs_entry *left, struct jailfs_entry *right)
{
	if (left->ns_id != right->ns_id)
		return ((left->ns_id > right->ns_id) -
		    (left->ns_id < right->ns_id));
	return ((left->slot > right->slot) - (left->slot < right->slot));
}

RB_PROTOTYPE_STATIC(jailfs_entry_tree, jailfs_entry, entry,
    jailfs_entry_compare);
RB_GENERATE_STATIC(jailfs_entry_tree, jailfs_entry, entry,
    jailfs_entry_compare);

void
jailfs_vnode_finalize(struct vnode *vp)
{
	atomic_set_int(&vp->v_refcnt, VREF_FINALIZE);
}

static struct jailfs_entry *
jailfs_entry_find_locked(struct jailfs_mount *kmp, uint64_t ns_id, u_int slot)
{
	struct jailfs_entry key;

	key.ns_id = ns_id;
	key.slot = slot;
	return (RB_FIND(jailfs_entry_tree, &kmp->entries, &key));
}

static ino_t
jailfs_inode(const struct jail_ns *ns, u_int slot)
{
	return (JAILFS_ROOT_INODE + jailns_id(ns) * JAILFS_SLOT_COUNT + slot);
}

static u_int
jailfs_entry_attr_slot(const struct jailfs_entry *entry)
{
	if (entry->slot == JAILFS_SLOT_DIR)
		return (JAILNS_ATTR_DIR);
	return (jailfs_ctrl_attr_slot(JAILFS_SLOT_CTRL(entry->slot)));
}

static int
jailfs_vnode_get(struct jailfs_mount *kmp, struct jail_ns *ns, u_int slot,
    struct vnode **vpp)
{
	struct jailfs_entry *entry, *spare = NULL;
	struct vnode *vp;
	uint64_t ns_id = jailns_id(ns);
	int error;

	for (;;) {
		if (jailns_is_dead(ns)) {
			error = ENOENT;
			break;
		}
		spin_lock(&kmp->entry_spin);
		entry = jailfs_entry_find_locked(kmp, ns_id, slot);
		if (entry != NULL) {
			vp = entry->vnode;
			vhold(vp);
			spin_unlock(&kmp->entry_spin);
			if (vget(vp, LK_SHARED) == 0) {
				if (vp->v_data == entry &&
				    !jailns_is_dead(ns)) {
					vn_unlock(vp);
					vdrop(vp);
					*vpp = vp;
					error = 0;
					break;
				}
				vput(vp);
			}
			vdrop(vp);
			continue;
		}
		spin_unlock(&kmp->entry_spin);
		if (spare == NULL) {
			spare = kmalloc(sizeof(*spare), M_JAILFS,
			    M_WAITOK | M_ZERO);
			spare->mount = kmp;
			spare->ns = ns;
			spare->ns_id = ns_id;
			spare->slot = slot;
			continue;
		}
		error = getnewvnode(VT_SYNTH, kmp->mount, &vp, 0, 0);
		if (error != 0)
			break;
		vp->v_type = slot == JAILFS_SLOT_DIR ? VDIR : VREG;
		spin_lock(&kmp->entry_spin);
		if (jailns_is_dead(ns)) {
			spin_unlock(&kmp->entry_spin);
			vp->v_type = VBAD;
			vx_put(vp);
			error = ENOENT;
			break;
		}
		if (jailfs_entry_find_locked(kmp, ns_id, slot) != NULL) {
			spin_unlock(&kmp->entry_spin);
			vp->v_type = VBAD;
			vx_put(vp);
			continue;
		}
		entry = spare;
		spare = NULL;
		jailns_hold(ns);
		entry->vnode = vp;
		RB_INSERT(jailfs_entry_tree, &kmp->entries, entry);
		vp->v_data = entry;
		spin_unlock(&kmp->entry_spin);
		vx_downgrade(vp);
		vn_unlock(vp);
		*vpp = vp;
		error = 0;
		break;
	}
	if (spare != NULL)
		kfree(spare, M_JAILFS);
	return (error);
}

int
jailfs_view_attach(struct jailfs_mount *kmp)
{
	struct vnode *vp;
	int error;

	spin_init(&kmp->entry_spin, "jfsent");
	RB_INIT(&kmp->entries);
	error = jailfs_vnode_get(kmp, kmp->view_root, JAILFS_SLOT_DIR, &vp);
	if (error != 0) {
		spin_uninit(&kmp->entry_spin);
		return (error);
	}
	vsetflags(vp, VROOT);
	kmp->root_vnode = vp;
	lockmgr(&jailfs_mounts_lock, LK_EXCLUSIVE);
	LIST_INSERT_HEAD(&jailfs_mounts, kmp, entry);
	lockmgr(&jailfs_mounts_lock, LK_RELEASE);
	return (0);
}

void
jailfs_view_detach(struct jailfs_mount *kmp)
{
	lockmgr(&jailfs_mounts_lock, LK_EXCLUSIVE);
	LIST_REMOVE(kmp, entry);
	lockmgr(&jailfs_mounts_lock, LK_RELEASE);
	KKASSERT(RB_EMPTY(&kmp->entries));
	kmp->root_vnode = NULL;
	spin_uninit(&kmp->entry_spin);
}

static void
jailfs_views_names_appeared(void)
{
	struct jailfs_mount *kmp;

	lockmgr(&jailfs_mounts_lock, LK_SHARED);
	LIST_FOREACH(kmp, &jailfs_mounts, entry)
		atomic_add_int(&kmp->mount->mnt_namecache_gen, 1);
	lockmgr(&jailfs_mounts_lock, LK_RELEASE);
}

static struct jailfs_held *
jailfs_views_collect_vnodes(struct jail_ns *ns, int slot_filter, u_int *countp)
{
	struct jailfs_mount *kmp;
	struct jailfs_entry *entry;
	struct jailfs_held *held;
	uint64_t ns_id = jailns_id(ns);
	u_int nmounts = 0, count = 0, per_mount, slot, first, last;

	if (slot_filter == JAILFS_SLOT_ALL) {
		first = JAILFS_SLOT_DIR;
		last = JAILFS_CTRL_COUNT;
		per_mount = JAILFS_SLOT_COUNT;
	} else {
		first = (u_int)slot_filter;
		last = (u_int)slot_filter;
		per_mount = 1;
	}

	lockmgr(&jailfs_mounts_lock, LK_SHARED);
	LIST_FOREACH(kmp, &jailfs_mounts, entry)
		++nmounts;
	held = kmalloc(sizeof(*held) * (nmounts * per_mount + 1),
	    M_JAILFS, M_WAITOK);
	LIST_FOREACH(kmp, &jailfs_mounts, entry) {
		spin_lock(&kmp->entry_spin);
		for (slot = first; slot <= last; ++slot) {
			entry = jailfs_entry_find_locked(kmp, ns_id, slot);
			if (entry == NULL)
				continue;
			vhold(entry->vnode);
			held[count].vnode = entry->vnode;
			held[count].mount = kmp;
			held[count].dir = (slot == JAILFS_SLOT_DIR);
			++count;
		}
		spin_unlock(&kmp->entry_spin);
	}
	lockmgr(&jailfs_mounts_lock, LK_RELEASE);
	*countp = count;
	return (held);
}

static void
jailfs_views_invalidate(struct jail_ns *ns, int slot_filter,
    struct jailfs_mount *origin, int cinv_flags)
{
	struct jailfs_held *held;
	struct vnode *vp;
	u_int count, i;

	held = jailfs_views_collect_vnodes(ns, slot_filter, &count);
	for (i = 0; i < count; ++i) {
		vp = held[i].vnode;
		if (held[i].mount != origin &&
		    (slot_filter != JAILFS_SLOT_ALL || held[i].dir))
			cache_inval_vp(vp, cinv_flags);
		jailfs_vnode_finalize(vp);
		if (VREFCNT(vp) <= 0 && vget(vp, LK_SHARED) == 0)
			vput(vp);
		vdrop(vp);
	}
	kfree(held, M_JAILFS);
}

ino_t
jailfs_entry_inode(const struct jailfs_entry *entry)
{
	return (jailfs_inode(entry->ns, entry->slot));
}

int
jailfs_entry_getattr(struct jailfs_entry *entry, struct jailns_attr *attrp)
{
	return (jailns_getattr(entry->ns, jailfs_entry_attr_slot(entry),
	    attrp));
}

int
jailfs_entry_setattr(struct jailfs_entry *entry, struct vnode *vp, uid_t uid,
    gid_t gid, mode_t mode, struct ucred *cred)
{
	return (jailns_setattr(entry->ns, jailfs_entry_attr_slot(entry), vp,
	    uid, gid, mode, cred));
}

bool
jailfs_entry_is_dead(const struct jailfs_entry *entry)
{
	return (jailns_is_dead(entry->ns));
}

void
jailfs_entry_reclaim(struct jailfs_entry *entry, struct vnode *vp)
{
	struct jailfs_mount *kmp = entry->mount;
	struct jail_ns *ns = entry->ns;

	spin_lock(&kmp->entry_spin);
	KKASSERT(entry->vnode == vp);
	RB_REMOVE(jailfs_entry_tree, &kmp->entries, entry);
	spin_unlock(&kmp->entry_spin);
	kfree(entry, M_JAILFS);
	jailns_drop(ns);
}

/* Caller holds jailns_lock_shared() or exclusive. */
static bool
jailfs_file_visible_locked(struct jail_ns *ns, u_int index)
{
	if (jailns_is_dead(ns))
		return (false);
	return (jailfs_ctrl_present(index, ns));
}

int
jailfs_entry_resolve(struct jailfs_entry *dir, struct nchandle *nch)
{
	struct jail_ns *ns = dir->ns;
	struct jail_ns *child, *target;
	struct vnode *vp;
	const char *name = nch->ncp->nc_name;
	size_t namelen = nch->ncp->nc_nlen;
	uint64_t gen;
	u_int slot;
	int index, error;
	bool valid;

	for (;;) {
		child = NULL;
		slot = JAILFS_SLOT_DIR;
		jailns_lock_shared();
		if (jailns_is_dead(ns)) {
			cache_setvp(nch, NULL);
			jailns_unlock();
			return (ENOENT);
		}
		gen = jailns_dirgen(ns);
		index = jailfs_ctrl_find(name, namelen);
		if (index >= 0 && jailfs_file_visible_locked(ns, (u_int)index)) {
			slot = JAILFS_CTRL_SLOT(index);
			target = ns;
			jailns_hold(target);
		} else if ((child = jailns_child_find(ns, name, namelen)) !=
		    NULL) {
			target = child;
			jailns_hold(target);
		} else {
			cache_setvp(nch, NULL);
			jailns_unlock();
			return (ENOENT);
		}
		jailns_unlock();

		error = jailfs_vnode_get(dir->mount, target, slot, &vp);
		if (error == ENOENT) {
			jailns_drop(target);
			continue;
		}
		if (error != 0) {
			jailns_drop(target);
			return (error);
		}

		jailns_lock_shared();
		if (jailns_is_dead(ns) || jailns_is_dead(target)) {
			valid = false;
		} else if (slot == JAILFS_SLOT_DIR) {
			valid = (jailns_dirgen(ns) == gen ||
			    jailns_child_find(ns, name, namelen) == target);
		} else {
			valid = jailfs_file_visible_locked(ns,
			    JAILFS_SLOT_CTRL(slot));
		}
		if (valid)
			cache_setvp(nch, vp);
		jailns_unlock();

		vrele(vp);
		jailns_drop(target);
		if (valid)
			return (0);
	}
}

int
jailfs_entry_lookup_parent(struct jailfs_entry *entry, struct vnode **vpp)
{
	struct jail_ns *parent;
	int error;

	if (entry->ns == entry->mount->view_root)
		return (EOPNOTSUPP);
	jailns_lock_shared();
	if (jailns_is_dead(entry->ns)) {
		parent = NULL;
	} else {
		parent = jailns_parent(entry->ns);
		jailns_hold(parent);
	}
	jailns_unlock();
	if (parent == NULL)
		return (ENOENT);
	error = jailfs_vnode_get(entry->mount, parent, JAILFS_SLOT_DIR, vpp);
	jailns_drop(parent);
	return (error);
}

int
jailfs_entry_readdir(struct jailfs_entry *entry, struct uio *uio, int *eofp)
{
	struct jail_ns *ns = entry->ns, *child;
	struct jailfs_dirent *batch;
	const char *name;
	ino_t inode;
	uint8_t type;
	off_t offset, rank;
	u_int count, i, index;
	bool hit_eof;
	int error;

	*eofp = 0;
	offset = uio->uio_offset;
	if (offset < 0)
		return (EINVAL);
	batch = kmalloc(sizeof(*batch) * JAILFS_READDIR_BATCH, M_JAILFS,
	    M_WAITOK);
	error = 0;
	hit_eof = false;
	while (error == 0 && !hit_eof) {
		count = 0;
		child = NULL;
		jailns_lock_shared();
		if (jailns_is_dead(ns)) {
			error = ENOENT;
		} else {
			while (count < JAILFS_READDIR_BATCH) {
				if (offset == 0) {
					inode = jailfs_inode(ns, JAILFS_SLOT_DIR);
					type = DT_DIR;
					name = ".";
				} else if (offset == 1) {
					inode = jailfs_inode(
					    ns == entry->mount->view_root ?
					    ns : jailns_parent(ns),
					    JAILFS_SLOT_DIR);
					type = DT_DIR;
					name = "..";
				} else if (offset < JAILFS_ENTRY_CHILDREN) {
					index = (u_int)(offset - JAILFS_ENTRY_CTRLS);
					inode = jailfs_inode(ns, JAILFS_CTRL_SLOT(index));
					type = DT_REG;
					name = jailfs_file_visible_locked(ns, index) ?
					    jailfs_ctrl_name(index) : NULL;
				} else {
					if (child == NULL) {
						child = jailns_child_first(ns);
						for (rank = offset - JAILFS_ENTRY_CHILDREN;
						    child != NULL && rank > 0; --rank)
							child = jailns_child_next(ns, child);
					} else {
						child = jailns_child_next(ns, child);
					}
					if (child == NULL) {
						hit_eof = true;
						break;
					}
					inode = jailfs_inode(child, JAILFS_SLOT_DIR);
					type = DT_DIR;
					name = jailns_name(child);
				}
				++offset;
				if (name == NULL)
					continue;
				batch[count].inode = inode;
				batch[count].type = type;
				batch[count].namelen = (uint8_t)strlen(name);
				batch[count].next_offset = offset;
				bcopy(name, batch[count].name,
				    batch[count].namelen + 1);
				++count;
			}
		}
		jailns_unlock();
		if (error != 0)
			break;
		for (i = 0; i < count; ++i) {
			if (vop_write_dirent(&error, uio, batch[i].inode,
			    batch[i].type, batch[i].namelen, batch[i].name)) {
				hit_eof = false;
				break;
			}
			uio->uio_offset = batch[i].next_offset;
		}
		if (i < count)
			break;
		if (hit_eof) {
			uio->uio_offset = offset;
			*eofp = 1;
		}
	}
	kfree(batch, M_JAILFS);
	return (error);
}

int
jailfs_entry_mkdir(struct jailfs_entry *dir, const char *name, size_t namelen,
    struct vnode *dvp, mode_t mode, struct ucred *cred, struct vnode **vpp)
{
	struct jailns_attr pattr;
	struct jail_ns *child, *removed;
	uid_t uid;
	int index;
	bool exists;
	int error;

	index = jailfs_ctrl_find(name, namelen);
	if (index >= 0) {
		jailns_lock_shared();
		exists = jailfs_file_visible_locked(dir->ns, (u_int)index);
		jailns_unlock();
		if (exists)
			return (EEXIST);
	}
	jailns_getattr(dir->ns, JAILNS_ATTR_DIR, &pattr);
	uid = vop_helper_create_uid(dvp->v_mount, pattr.mode, pattr.uid,
	    cred, &mode);
	error = jailns_create(dir->ns, name, namelen, uid, pattr.gid, mode,
	    &child);
	if (error != 0)
		return (error);
	jailfs_views_names_appeared();
	error = jailfs_vnode_get(dir->mount, child, JAILFS_SLOT_DIR, vpp);
	if (error != 0 &&
	    jailns_destroy(dir->ns, name, namelen, child, &removed) == 0) {
		jailfs_views_invalidate(removed, JAILFS_SLOT_ALL, NULL,
		    CINV_DESTROY);
		jailns_drop(removed);
	}
	jailns_drop(child);
	return (error);
}

int
jailfs_entry_rmdir(struct jailfs_entry *dir, struct nchandle *nch)
{
	struct jailfs_entry *child_entry;
	struct jail_ns *expected, *child;
	struct vnode *cvp;
	const char *name = nch->ncp->nc_name;
	size_t namelen = nch->ncp->nc_nlen;
	int index, error;
	bool visible;

	index = jailfs_ctrl_find(name, namelen);
	if (index >= 0) {
		jailns_lock_shared();
		visible = jailfs_file_visible_locked(dir->ns, (u_int)index);
		jailns_unlock();
		if (visible)
			return (ENOTDIR);
	}
	expected = NULL;
	cvp = nch->ncp->nc_vp;
	if (cvp != NULL && cvp->v_type == VDIR && cvp->v_data != NULL) {
		child_entry = (struct jailfs_entry *)cvp->v_data;
		expected = child_entry->ns;
	}
	error = jailns_destroy(dir->ns, name, namelen, expected, &child);
	if (error != 0)
		return (error);
	cache_unlink(nch);
	jailfs_views_invalidate(child, JAILFS_SLOT_ALL, dir->mount,
	    CINV_DESTROY);
	jailns_drop(child);
	return (0);
}

int
jailfs_entry_create(struct jailfs_entry *dir, const char *name, size_t namelen,
    struct ucred *cred, struct vnode **vpp)
{
	struct jail_ns *ns = dir->ns;
	int index, error;
	bool exists;

	index = jailfs_ctrl_find(name, namelen);
	if (index < 0)
		return (EOPNOTSUPP);
	jailns_lock_shared();
	if (jailns_is_dead(ns)) {
		jailns_unlock();
		return (ENOENT);
	}
	if (jailns_child_find(ns, name, namelen) != NULL) {
		jailns_unlock();
		return (EISDIR);
	}
	exists = jailfs_ctrl_present((u_int)index, ns);
	jailns_unlock();
	if (!exists) {
		error = jailfs_ctrl_create((u_int)index, ns, cred);
		if (error != 0)
			return (error);
		jailfs_views_names_appeared();
	}
	return (jailfs_vnode_get(dir->mount, ns, JAILFS_CTRL_SLOT(index), vpp));
}

int
jailfs_entry_remove(struct jailfs_entry *dir, struct nchandle *nch,
    struct ucred *cred)
{
	struct jail_ns *ns = dir->ns;
	const char *name = nch->ncp->nc_name;
	size_t namelen = nch->ncp->nc_nlen;
	int index, error;

	index = jailfs_ctrl_find(name, namelen);
	if (index < 0) {
		jailns_lock_shared();
		error = jailns_child_find(ns, name, namelen) != NULL ?
		    EISDIR : ENOENT;
		jailns_unlock();
		return (error);
	}
	error = jailfs_ctrl_remove((u_int)index, ns, cred);
	if (error != 0)
		return (error);
	cache_unlink(nch);
	jailfs_views_invalidate(ns, (int)JAILFS_CTRL_SLOT(index), dir->mount,
	    0);
	return (0);
}
