/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * DragonFly jailfs: per-mount views, unified vnode cache, and open state.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/jailns.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/mount.h>
#include <sys/spinlock2.h>
#include <sys/tree.h>
#include <sys/vnode.h>


#include "jailfs.h"

#define JAILFS_ROOT_INODE	2
#define JAILFS_SLOT_DIR		0

struct jailfs_entry {
	RB_ENTRY(jailfs_entry)	 entry;
	struct jailfs_mount	*mount;
	struct jail_ns		*ns;		/* held */
	uint64_t		 ns_id;
	u_int			 slot;		/* 0: dir */
	struct vnode		*vnode;		/* entry_spin */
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
