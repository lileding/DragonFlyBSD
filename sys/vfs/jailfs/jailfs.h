/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * DragonFly jailfs: shared mount arguments and kernel declarations.
 */
#ifndef _VFS_JAILFS_JAILFS_H_
#define _VFS_JAILFS_JAILFS_H_

#include <sys/types.h>

/*
 * Mount arguments passed from mount_jailfs(8) to mount(2).
 * source names an absolute path in the kernel jailns tree (e.g. "/" or
 * "/desktop").  NULL mount data defaults to "/".
 */
struct jailfs_mount_info {
	const char	*source;
};

#ifdef _KERNEL

#include <sys/malloc.h>
#include <sys/queue.h>
#include <sys/spinlock.h>
#include <sys/tree.h>

struct jail_ns;
struct jailns_attr;
struct mount;
struct nchandle;
struct ucred;
struct uio;
struct vnode;
struct vop_ops;
struct jailfs_entry;

RB_HEAD(jailfs_entry_tree, jailfs_entry);

struct jailfs_mount {
	struct mount			*mount;
	struct jail_ns			*view_root;
	struct vnode			*root_vnode;
	struct spinlock			entry_spin;
	struct jailfs_entry_tree	entries;
	LIST_ENTRY(jailfs_mount)	entry;
};

MALLOC_DECLARE(M_JAILFS);

extern struct vop_ops jailfs_vnode_vops;

int	jailfs_view_attach(struct jailfs_mount *);
void	jailfs_view_detach(struct jailfs_mount *);
ino_t	jailfs_entry_inode(const struct jailfs_entry *);
int	jailfs_entry_getattr(struct jailfs_entry *, struct jailns_attr *);
int	jailfs_entry_setattr(struct jailfs_entry *, struct vnode *, uid_t,
	    gid_t, mode_t, struct ucred *);
bool	jailfs_entry_is_dead(const struct jailfs_entry *);
int	jailfs_entry_resolve(struct jailfs_entry *, struct nchandle *);
int	jailfs_entry_lookup_parent(struct jailfs_entry *, struct vnode **);
int	jailfs_entry_readdir(struct jailfs_entry *, struct uio *, int *);
int	jailfs_entry_mkdir(struct jailfs_entry *, const char *, size_t,
	    struct vnode *, mode_t, struct ucred *, struct vnode **);
int	jailfs_entry_rmdir(struct jailfs_entry *, struct nchandle *);
void	jailfs_entry_reclaim(struct jailfs_entry *, struct vnode *);
void	jailfs_vnode_finalize(struct vnode *);

#endif /* _KERNEL */
#endif /* _VFS_JAILFS_JAILFS_H_ */
