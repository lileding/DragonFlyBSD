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

struct file;
struct jail_ns;
struct jailns_attr;
struct knote;
struct mount;
struct nchandle;
struct proc;
struct sbuf;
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
	uint64_t			mount_seq;
	TAILQ_ENTRY(jailfs_mount)	entry;
};

MALLOC_DECLARE(M_JAILFS);

extern struct vop_ops jailfs_vnode_vops;

int	jailfs_view_attach(struct jailfs_mount *);
void	jailfs_view_detach(struct jailfs_mount *);
void	jailfs_ns_evicted(struct jail_ns *);
void	jailfs_ns_appeared(void);
int	jailfs_resolve_ns_path(struct jail_ns *, struct proc *,
	    struct ucred *, char *, size_t);

/* Unified entry VOP back ends (directories and controller files). */
ino_t	jailfs_entry_inode(const struct jailfs_entry *);
int	jailfs_entry_getattr(struct jailfs_entry *, struct jailns_attr *);
int	jailfs_entry_setattr(struct jailfs_entry *, struct vnode *, uid_t,
	    gid_t, mode_t, struct ucred *);
bool	jailfs_entry_is_dead(const struct jailfs_entry *);
bool	jailfs_entry_is_readonly(const struct jailfs_entry *);
void	jailfs_entry_reclaim(struct jailfs_entry *, struct vnode *);
void	jailfs_vnode_finalize(struct vnode *);

/* Directory VOP back ends. */
int	jailfs_entry_resolve(struct jailfs_entry *, struct nchandle *);
int	jailfs_entry_lookup_parent(struct jailfs_entry *, struct vnode **);
int	jailfs_entry_readdir(struct jailfs_entry *, struct uio *, int *);
int	jailfs_entry_mkdir(struct jailfs_entry *, const char *, size_t,
	    struct vnode *, mode_t, struct ucred *, struct vnode **);
int	jailfs_entry_rmdir(struct jailfs_entry *, struct nchandle *);
int	jailfs_entry_create(struct jailfs_entry *, const char *, size_t,
	    struct ucred *, struct vnode **);
int	jailfs_entry_remove(struct jailfs_entry *, struct nchandle *,
	    struct ucred *);

/* Controller file VOP back ends. */
int	jailfs_entry_open(struct jailfs_entry *, struct file *);
int	jailfs_entry_close(struct jailfs_entry *, struct vnode *,
	    struct file *);
int	jailfs_entry_truncate(struct jailfs_entry *, struct file *);
int	jailfs_entry_read(struct jailfs_entry *, struct uio *, struct file *);
int	jailfs_entry_write(struct jailfs_entry *, struct uio *, int,
	    struct file *);
int	jailfs_entry_kqfilter(struct jailfs_entry *, struct knote *);

/* Controller interface table (jailfs_ctrl.c). */
#define JAILFS_CTRL_EXEC	3
#define JAILFS_CTRL_ID		4
#define JAILFS_CTRL_COUNT	10
#define JAILFS_STORE_LIMIT_MAX	(64 * 1024)

struct jailfs_store_ctx {
	uint64_t	 open_gen;
	struct ucred	*cred;
	pid_t		 caller_pid;
	uint64_t	 caller_forkid;
	struct jail_ns	*writer_ns;
};

const char	*jailfs_ctrl_name(u_int);
u_int		 jailfs_ctrl_attr_slot(u_int);
bool		 jailfs_ctrl_readable(u_int);
bool		 jailfs_ctrl_writable(u_int);
bool		 jailfs_ctrl_is_static(u_int);
bool		 jailfs_ctrl_notifies(u_int);
size_t		 jailfs_ctrl_store_limit(u_int);
int		 jailfs_ctrl_find(const char *, size_t);
bool		 jailfs_ctrl_present(u_int, const struct jail_ns *);
int		 jailfs_ctrl_create(u_int, struct jail_ns *, struct ucred *);
int		 jailfs_ctrl_remove(u_int, struct jail_ns *, struct ucred *);
int		 jailfs_ctrl_load(u_int, struct jail_ns *, struct sbuf *);
int		 jailfs_ctrl_store(u_int, struct jail_ns *, const char *,
		    size_t, const struct jailfs_store_ctx *);
int		 jailfs_ctrl_kqfilter(u_int, struct jail_ns *, struct knote *);

#endif /* _KERNEL */
#endif /* _VFS_JAILFS_JAILFS_H_ */
