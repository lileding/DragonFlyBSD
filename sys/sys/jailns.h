/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Management namespaces (jailns): the kernel's single, global namespace
 * hierarchy.  Filesystem views (jailfs) and process tracking build on this
 * interface; the tree itself does not depend on any view being mounted.
 */
#ifndef _SYS_JAILNS_H_
#define _SYS_JAILNS_H_

#if !defined(_KERNEL)
#error "This file should not be included by userland programs."
#endif

#include <sys/types.h>
#include <sys/param.h>
#include <sys/namecache.h>

struct jail_ns;
struct jailns_vis;
struct knote;
struct lwp;
struct mount;
struct nchandle;
struct prison;
struct proc;
struct sbuf;
struct sockaddr_storage;
struct syscaps;
struct thread;
struct ucred;
struct vnode;

/* Attribute slots stored per namespace (shared across all mount views). */
#define JAILNS_ATTR_DIR		0
#define JAILNS_ATTR_PIDS	1
#define JAILNS_ATTR_KILL	2
#define JAILNS_ATTR_EVENTS	3
#define JAILNS_ATTR_CONF	4
#define JAILNS_ATTR_CAPABILITY	5
#define JAILNS_ATTR_VISIBILITY	6
#define JAILNS_ATTR_EXEC	7
#define JAILNS_ATTR_ROOT	8
#define JAILNS_ATTR_ID		9
#define JAILNS_ATTR_ISOLATION	10
#define JAILNS_ATTR_COUNT	11

/* Isolation dimension flags for jail.isolation (sealed on first use). */
#define JAILNS_ISO_PROC		0x0001U
#define JAILNS_ISO_VALID	JAILNS_ISO_PROC

/* Visibility permission bits for jail.visibility rules. */
#define JAILNS_VIS_R		0x01
#define JAILNS_VIS_W		0x02
#define JAILNS_VIS_X		0x04
#define JAILNS_VIS_C		0x08
#define JAILNS_VIS_ALL		(JAILNS_VIS_R | JAILNS_VIS_W | \
				 JAILNS_VIS_X | JAILNS_VIS_C)
/* Lookup request flag: also accept a directory leading to a visible path. */
#define JAILNS_VIS_ANCESTOR	0x80
#define JAILNS_VIS_MAX_RULES	256

struct jailns_vis_spec {
	const char	*path;
	uint16_t	 pathlen;
	uint8_t		 perms;
};

struct jailns_attr {
	uid_t	uid;
	gid_t	gid;
	mode_t	mode;
};

/*
 * The hierarchy lock protects topology, membership lists, closed state,
 * pins, attributes, and dead flags.  It ranks after vnode and namecache
 * locks; releasing a namespace reference never takes it.
 */
void		jailns_lock_shared(void);
void		jailns_lock_exclusive(void);
void		jailns_unlock(void);

/* The root namespace always exists and is never destroyed. */
struct jail_ns	*jailns_root(void);
void		jailns_hold(struct jail_ns *);
void		jailns_drop(struct jail_ns *);

/* Immutable after creation; no lock needed. */
uint64_t	jailns_id(const struct jail_ns *);
struct jail_ns	*jailns_parent(const struct jail_ns *);
bool		jailns_is_dead(const struct jail_ns *);
bool		jailns_is_root(const struct jail_ns *);
bool		jailns_is_within(const struct jail_ns *,
		    const struct jail_ns *);
struct jail_ns	*jailns_intersect_ns(struct jail_ns *, struct jail_ns *);
struct jail_ns	*jailns_curproc_ns(void);

/* Takes the hierarchy lock; true once a child or process has used ns. */
bool		jailns_is_sealed(const struct jail_ns *);

/*
 * Hook invoked (unlocked) when a namespace is evicted automatically by the
 * kernel (e.g. transient teardown) so mounted jailfs views drop stale caches.
 */
typedef void (*jailns_evict_hook_t)(struct jail_ns *);
typedef void (*jailns_appear_hook_t)(void);
typedef int (*jailns_path_hook_t)(struct jail_ns *, struct proc *,
		    struct ucred *, char *, size_t);
void		jailns_set_evict_hook(jailns_evict_hook_t);
void		jailns_set_appear_hook(jailns_appear_hook_t);
void		jailns_set_path_hook(jailns_path_hook_t);
struct jail_ns	*jailns_proc_ns(struct proc *);
int		jailns_ns_path(struct jail_ns *, struct proc *,
		    struct ucred *, char *, size_t);
u_int		jailns_depth_locked(const struct jail_ns *);
int		jailns_relpath(struct jail_ns *, struct jail_ns *,
		    char *, size_t);

/* Caller holds the hierarchy lock; results are valid until released. */
const char	*jailns_name(const struct jail_ns *);
uint64_t	jailns_dirgen(const struct jail_ns *);
struct jail_ns	*jailns_child_find(struct jail_ns *, const char *, size_t);
struct jail_ns	*jailns_child_first(struct jail_ns *);
struct jail_ns	*jailns_child_next(struct jail_ns *, struct jail_ns *);

/* Tree operations; take the hierarchy lock themselves. */
int		jailns_create(struct jail_ns *, const char *, size_t,
		    uid_t, gid_t, mode_t, struct jail_ns **);
int		jailns_destroy(struct jail_ns *, const char *, size_t,
		    struct jail_ns *, struct jail_ns **);

/* Resolves an absolute path in the namespace tree and pins the target. */
int		jailns_lookup_and_pin(const char *, struct jail_ns **);
void		jailns_unpin(struct jail_ns *);

/*
 * Attributes (uid/gid/mode) live on the kernel namespace so all mount views
 * share the same delegated permissions.
 */
int		jailns_getattr(struct jail_ns *, u_int, struct jailns_attr *);
int		jailns_setattr(struct jail_ns *, u_int, struct vnode *,
		    uid_t, gid_t, mode_t, struct ucred *);
uint64_t	jailns_ctrl_gen(struct jail_ns *, u_int);

/*
 * Process membership.  Every process belongs to exactly one namespace
 * through p_ns (held until reaped) and sits on p_ns->procs until exit1().
 */
void		jailns_proc_init0(struct proc *);
bool		jailns_proc_fork_blocked(struct proc *);
void		jailns_proc_fork(struct proc *, struct proc *);
void		jailns_proc_exec(struct proc *);
void		jailns_proc_exit(struct proc *);
void		jailns_proc_reap(struct proc *);

/*
 * SIGKILLs every live process in the namespace's subtree.  The entire subtree
 * stays closed to forks and migration until it has no live process left.
 */
int		jailns_kill(struct jail_ns *);

/*
 * jail.conf static configuration (optional, sealed on first use).
 */
#define JAILNS_CONF_MAX_IPS	64
#define JAILNS_CONF_F_TRANSIENT	0x0001
#define JAILNS_CONF_F_HOST	0x0002
#define JAILNS_CONF_F_IPV4	0x0004
#define JAILNS_CONF_F_IPV6	0x0008
#define JAILNS_CONF_F_INIT	0x0010

struct jailns_conf {
	uint32_t		 flags;
	uint64_t		 caps_mask;
	uint64_t		 caps_val;
	u_int			 nips;
	struct sockaddr_storage	*ips;
	char			 host[MAXHOSTNAMELEN];
};

bool		jailns_conf_present(const struct jail_ns *);
int		jailns_conf_create(struct jail_ns *, struct ucred *);
int		jailns_conf_remove(struct jail_ns *, struct ucred *);
int		jailns_conf_get(struct jail_ns *, struct jailns_conf *);
void		jailns_conf_free(struct jailns_conf *);
int		jailns_conf_set(struct jail_ns *, const struct jailns_conf *,
		    uint64_t, struct ucred *);

struct jailns_fd_root {
	struct vnode	*rdir;
	struct vnode	*jdir;
	struct vnode	*cdir;
	struct nchandle	 nrdir;
	struct nchandle	 njdir;
	struct nchandle	 ncdir;
};

int		jailns_fd_root_prep(struct nchandle *, struct ucred *, bool,
		    struct jailns_fd_root *);
void		jailns_fd_root_swap_locked(struct proc *,
		    struct jailns_fd_root *, struct jailns_fd_root *);
void		jailns_fd_root_drop(struct jailns_fd_root *);

/*
 * jail.root filesystem root / traditional prison (optional, sealed on first use).
 */
bool		jailns_root_present(const struct jail_ns *);
int		jailns_root_create(struct jail_ns *, struct ucred *);
int		jailns_root_remove(struct jail_ns *, struct ucred *);
int		jailns_root_get(struct jail_ns *, char *, size_t);
int		jailns_root_set(struct jail_ns *, const char *, size_t,
		    uint64_t, struct ucred *);

/*
 * jail.id read-only prison identifier (present when eff_prison != NULL).
 */
bool		jailns_id_present(const struct jail_ns *);
int		jailns_id_get(struct jail_ns *, int *);

/* jail.isolation: per-dimension isolation flags (optional, sealed on first use). */
bool		jailns_iso_present(const struct jail_ns *);
int		jailns_iso_create(struct jail_ns *, struct ucred *);
int		jailns_iso_remove(struct jail_ns *, struct ucred *);
int		jailns_iso_get(struct jail_ns *, uint32_t *);
int		jailns_iso_set(struct jail_ns *, uint32_t, uint64_t,
		    struct ucred *);

/*
 * jail.capability static restrictions (optional, sealed on first use).
 */
bool		jailns_cap_present(const struct jail_ns *);
int		jailns_cap_create(struct jail_ns *, struct ucred *);
int		jailns_cap_remove(struct jail_ns *, struct ucred *);
int		jailns_cap_get(struct jail_ns *, struct syscaps *);
int		jailns_cap_set(struct jail_ns *, const struct syscaps *,
		    uint64_t, struct ucred *);

/*
 * jail.visibility static path policy (optional, sealed on first use).
 */
bool		jailns_vis_present(const struct jail_ns *);
int		jailns_vis_create(struct jail_ns *, struct ucred *);
int		jailns_vis_remove(struct jail_ns *, struct ucred *);
int		jailns_vis_format(struct jail_ns *, struct sbuf *);
int		jailns_vis_set(struct jail_ns *, const struct jailns_vis_spec *,
		    u_int, uint64_t, struct ucred *);
bool		jailns_vis_active(struct thread *);
int		jailns_vis_resolve_path(struct nchandle *, struct nchandle *,
		    int, char *, size_t, char **, char **);
int		jailns_vis_check_nch(struct thread *, struct nchandle *,
		    struct nchandle *, int, uint8_t);
int		jailns_vis_check_pair(struct thread *, const char *,
		    const char *, bool);
#define JAILNS_VIS_STACK_RENLOCKS 16

struct jailns_vis_renlock_ent {
	struct mount	*mp;
	bool		 excl;
};

struct jailns_vis_renlocks {
	struct jailns_vis_renlock_ent	 stack[JAILNS_VIS_STACK_RENLOCKS];
	struct jailns_vis_renlock_ent	*ents;
	int				 count;
	int				 cap;
	int				 locked;
};

void		jailns_vis_renlocks_init(struct jailns_vis_renlocks *);
void		jailns_vis_renlocks_release(struct jailns_vis_renlocks *);
int		jailns_vis_renlocks_acquire(struct mount *, struct mount *,
		    struct nchandle *, bool, struct jailns_vis_renlocks *);
void		jailns_vis_renlocks_acquire_pair(struct mount *,
		    struct mount *, struct jailns_vis_renlocks *);
int		jailns_vis_vnode_backing_mount(struct vnode *,
		    struct mount **);
bool		jailns_vis_hide_eacces(struct thread *, struct nchandle *,
		    struct nchandle *, int);
bool		jailns_vis_path_visible(struct thread *, const char *,
		    size_t, uint8_t);

/*
 * jail.events.  A namespace is populated while it or a descendant has a
 * live process.  Waiters attach knotes directly to the namespace so changes
 * reach every view and opener.
 */
bool		jailns_events_populated(const struct jail_ns *);
int		jailns_events_kqfilter(struct jail_ns *, struct knote *);

/* Transfers process pid (0: caller_pid/caller_forkid) outward into ns. */
int		jailns_proc_migrate(struct jail_ns *, pid_t, struct ucred *,
		    pid_t, uint64_t, struct jail_ns *);

/* Volunteer next-execve boundary entry (present only on boundary nodes). */
bool		jailns_exec_present(const struct jail_ns *);
bool		jailns_exec_is_armed(const struct jail_ns *);
int		jailns_exec_set(struct jail_ns *, bool, struct ucred *,
		    pid_t, uint64_t, struct jail_ns *);
int		jailns_exec_prepare(struct proc *, bool, struct jail_ns **,
		    struct jailns_vis **, struct prison **,
		    struct nchandle *);
void		jailns_exec_cleanup(struct lwp *, struct jail_ns *,
		    struct jailns_vis *, struct prison *, struct nchandle *);
bool		jailns_exec_nosuid(struct proc *, struct jail_ns *);
int		jailns_proc_exec_commit(struct proc *, struct jail_ns *,
		    struct jailns_vis *, struct prison *, struct nchandle *);

/* Unified traditional jail(2) and jail_attach(2) integration. */
int		jailns_jail_attach(struct prison *, struct jail_ns *);
int		jailns_jail_create(struct prison *, const char *,
		    const char *, const struct sockaddr_storage *, u_int);

/* Live direct members' pids; free with jailns_procs_free(). */
void		jailns_procs_snapshot(struct jail_ns *, pid_t **, u_int *);
void		jailns_procs_free(pid_t *);

#endif /* _SYS_JAILNS_H_ */
