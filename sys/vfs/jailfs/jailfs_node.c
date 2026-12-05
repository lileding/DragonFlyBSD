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
#include <sys/malloc.h>
#include <sys/mount.h>
#include <sys/namecache.h>
#include <sys/spinlock2.h>
#include <sys/tree.h>
#include <sys/uio.h>
#include <sys/vnode.h>


#include "jailfs.h"

#define JAILFS_ROOT_INODE	2
#define JAILFS_SLOT_DIR		0
#define JAILFS_ENTRY_CHILDREN	2
#define JAILFS_READDIR_BATCH	16

struct jailfs_entry {
	RB_ENTRY(jailfs_entry)	 entry;
	struct jailfs_mount	*mount;
	struct jail_ns		*ns;		/* held */
	uint64_t		 ns_id;
	u_int			 slot;		/* 0: dir */
	struct vnode		*vnode;		/* entry_spin */
};

struct jailfs_dirent {
	ino_t			 inode;
	uint8_t			 type;
	uint8_t			 namelen;
	off_t			 next_offset;
	char			 name[NAME_MAX + 1];
};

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
	return (JAILFS_ROOT_INODE + jailns_id(ns) + slot);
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
	return (0);
}

void
jailfs_view_detach(struct jailfs_mount *kmp)
{
	KKASSERT(RB_EMPTY(&kmp->entries));
	kmp->root_vnode = NULL;
	spin_uninit(&kmp->entry_spin);
}

ino_t
jailfs_entry_inode(const struct jailfs_entry *entry)
{
	return (jailfs_inode(entry->ns, entry->slot));
}

int
jailfs_entry_getattr(struct jailfs_entry *entry, struct jailns_attr *attrp)
{
	return (jailns_getattr(entry->ns, JAILNS_ATTR_DIR, attrp));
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

int
jailfs_entry_resolve(struct jailfs_entry *dir, struct nchandle *nch)
{
	struct jail_ns *ns = dir->ns;
	struct jail_ns *child;
	struct vnode *vp;
	const char *name = nch->ncp->nc_name;
	size_t namelen = nch->ncp->nc_nlen;
	uint64_t gen;
	int error;
	bool valid;

	for (;;) {
		jailns_lock_shared();
		if (jailns_is_dead(ns)) {
			cache_setvp(nch, NULL);
			jailns_unlock();
			return (ENOENT);
		}
		gen = jailns_dirgen(ns);
		child = jailns_child_find(ns, name, namelen);
		if (child == NULL) {
			cache_setvp(nch, NULL);
			jailns_unlock();
			return (ENOENT);
		}
		jailns_hold(child);
		jailns_unlock();

		error = jailfs_vnode_get(dir->mount, child, JAILFS_SLOT_DIR, &vp);
		if (error == ENOENT) {
			jailns_drop(child);
			continue;
		}
		if (error != 0) {
			jailns_drop(child);
			return (error);
		}

		jailns_lock_shared();
		valid = !jailns_is_dead(ns) && !jailns_is_dead(child) &&
		    (jailns_dirgen(ns) == gen ||
		    jailns_child_find(ns, name, namelen) == child);
		if (valid)
			cache_setvp(nch, vp);
		jailns_unlock();

		vrele(vp);
		jailns_drop(child);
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
	off_t offset, rank;
	u_int count, i;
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
					name = ".";
				} else if (offset == 1) {
					inode = jailfs_inode(
					    ns == entry->mount->view_root ?
					    ns : jailns_parent(ns),
					    JAILFS_SLOT_DIR);
					name = "..";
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
					name = jailns_name(child);
				}
				++offset;
				batch[count].inode = inode;
				batch[count].type = DT_DIR;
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
