/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Management namespaces (jailns): the global namespace hierarchy.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/jailns.h>
#include <sys/caps.h>
#include <sys/event.h>
#include <sys/filedesc.h>
#include <sys/jail.h>
#include <sys/kern_syscall.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mount.h>
#include <sys/namecache.h>
#include <sys/nlookup.h>
#include <sys/proc.h>
#include <sys/procctl.h>
#include <sys/queue.h>
#include <sys/refcount.h>
#include <sys/sbuf.h>
#include <sys/signalvar.h>
#include <sys/socket.h>
#include <sys/spinlock2.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/tree.h>
#include <sys/vnode.h>

static MALLOC_DEFINE(M_JAILNS, "jailns", "Jail management namespaces");

RB_HEAD(jailns_children, jail_ns);
LIST_HEAD(jailns_procs, proc);

struct jailns_vis_rule {
	char		*path;
	uint16_t	 pathlen;
	uint8_t		 perms;
};

struct jailns_vis {
	struct jailns_vis	*parent;
	u_int			 refs;
	u_int			 nrules;
	struct jailns_vis_rule	 rules[];
};

#define JAILNS_F_SEALED		0x0001
#define JAILNS_F_WAS_POPULATED	0x0002
#define JAILNS_F_HAS_CONF	0x0004
#define JAILNS_F_TRANSIENT	0x0008
#define JAILNS_F_HAS_CAPS	0x0010
#define JAILNS_F_HAS_VIS	0x0020
#define JAILNS_F_HAS_ROOT	0x0040
#define JAILNS_F_HAS_ISO	0x0080
#define JAILNS_F_INIT_DEAD	0x0100

struct jail_ns {
	struct jail_ns		*parent;
	RB_ENTRY(jail_ns)	sibling;
	struct jailns_children	children;
	/* Direct live member processes until exit1(); hierarchy lock. */
	struct jailns_procs	procs;
	u_int			refs;
	/* Live processes in subtree until exit1(); hierarchy lock. */
	u_int			nlive;
	/* Non-zero while subtree is closed by kill until nlive == 0. */
	u_int			closed;
	/* Active mounts keeping this node alive; hierarchy lock. */
	u_int			pins;
	/* Bumped on child create/destroy; hierarchy lock. */
	uint64_t		dirgen;
	/* jail.events waiters. */
	struct kqinfo		events;
	/* Directory and controller permissions; hierarchy lock. */
	struct jailns_attr	attrs[JAILNS_ATTR_COUNT];
	uint64_t		ctrl_gen[JAILNS_ATTR_COUNT];
	/* JAILNS_F_* state flags; protected by the hierarchy lock. */
	uint32_t		flags;
	volatile int		dead;
	__syscaps_t		local_caps;
	__syscaps_t		eff_caps;
	struct jailns_vis	*local_vis;
	struct jailns_vis	*eff_vis;
	struct prison		*local_prison;
	struct prison		*eff_prison;
	uint32_t		 local_iso;
	uint32_t		 eff_iso;
	struct jailns_proc_dom	*local_proc_dom;
	struct jailns_proc_dom	*eff_proc_dom;
	struct jail_ns		*eff_init_ns;
	struct proc		*init_proc;
	struct sysreaper	*init_reaper;
	char			*local_root_path;
	uint32_t		 conf_flags;
	uint64_t		 conf_caps_mask;
	uint64_t		 conf_caps_val;
	struct sockaddr_storage	*conf_ips;
	u_int			 conf_nips;
	char			 conf_host[MAXHOSTNAMELEN];
	uint64_t		 id;
	char			name[NAME_MAX + 1];
};

static struct lock jailns_hierarchy_lock =
    LOCK_INITIALIZER("jailns", 0, 0);

static struct lock jailns_evict_lock =
    LOCK_INITIALIZER("jnsevict", 0, 0);
static struct lock jailns_path_hook_lock =
    LOCK_INITIALIZER("jnspath", 0, 0);
static jailns_evict_hook_t jailns_evict_hook;
static jailns_appear_hook_t jailns_appear_hook;
static jailns_path_hook_t jailns_path_hook;

static struct lock jailns_legacy_lock =
    LOCK_INITIALIZER("jnsleg", 0, 0);
static char jailns_legacy_parent[MAXPATHLEN] = "/legacy/jails";

SYSCTL_NODE(_kern, OID_AUTO, jailns, CTLFLAG_RW, 0,
    "Jail management namespaces");

static int
jailns_validate_path_buf(char *buf)
{
	size_t len, clen;
	const char *p, *end;

	len = strlen(buf);
	if (len == 0 || len >= MAXPATHLEN || buf[0] != '/')
		return (EINVAL);
	p = buf;
	while (*p != '\0') {
		while (*p == '/')
			++p;
		if (*p == '\0')
			break;
		end = p;
		while (*end != '\0' && *end != '/')
			++end;
		clen = (size_t)(end - p);
		if (clen > NAME_MAX || (clen == 1 && p[0] == '.') ||
		    (clen == 2 && p[0] == '.' && p[1] == '.'))
			return (EINVAL);
		p = end;
	}
	while (len > 1 && buf[len - 1] == '/')
		buf[--len] = '\0';
	return (0);
}

static int
sysctl_jailns_legacy_parent(SYSCTL_HANDLER_ARGS)
{
	char *buf;
	int error;

	if (req->newptr != NULL && jailed(req->td->td_ucred))
		return (EPERM);
	buf = kmalloc(MAXPATHLEN, M_JAILNS, M_WAITOK);
	lockmgr(&jailns_legacy_lock, LK_SHARED);
	strlcpy(buf, jailns_legacy_parent, MAXPATHLEN);
	lockmgr(&jailns_legacy_lock, LK_RELEASE);

	error = sysctl_handle_string(oidp, buf, MAXPATHLEN, req);
	if (error == 0 && req->newptr != NULL) {
		error = jailns_validate_path_buf(buf);
		if (error == 0) {
			lockmgr(&jailns_legacy_lock, LK_EXCLUSIVE);
			strlcpy(jailns_legacy_parent, buf,
			    sizeof(jailns_legacy_parent));
			lockmgr(&jailns_legacy_lock, LK_RELEASE);
		}
	}
	kfree(buf, M_JAILNS);
	return (error);
}

SYSCTL_PROC(_kern_jailns, OID_AUTO, legacy_parent,
    CTLTYPE_STRING | CTLFLAG_RW, NULL, 0, sysctl_jailns_legacy_parent, "A",
    "Parent namespace of the jails created by jail(2)");

static const mode_t jailns_default_modes[JAILNS_ATTR_COUNT] = {
	[JAILNS_ATTR_DIR] =	0755,
	[JAILNS_ATTR_PIDS] =	0644,
	[JAILNS_ATTR_KILL] =	0200,
	[JAILNS_ATTR_EVENTS] =	0444,
	[JAILNS_ATTR_CONF] =	0644,
	[JAILNS_ATTR_CAPABILITY] = 0644,
	[JAILNS_ATTR_VISIBILITY] = 0644,
	[JAILNS_ATTR_EXEC] =	0644,
	[JAILNS_ATTR_ROOT] =	0644,
	[JAILNS_ATTR_ID] =	0444,
	[JAILNS_ATTR_ISOLATION] = 0644,
};

static struct jail_ns jailns_root_node = {
	.children = RB_INITIALIZER(jailns_root_node.children),
	.procs = LIST_HEAD_INITIALIZER(jailns_root_node.procs),
	.refs = 1,
	.flags = JAILNS_F_SEALED | JAILNS_F_WAS_POPULATED,
	.id = 0,
	.attrs = {
		[JAILNS_ATTR_DIR] =	{ 0, 0, 0755 },
		[JAILNS_ATTR_PIDS] =	{ 0, 0, 0644 },
		[JAILNS_ATTR_KILL] =	{ 0, 0, 0200 },
		[JAILNS_ATTR_EVENTS] =	{ 0, 0, 0444 },
		[JAILNS_ATTR_CONF] =	{ 0, 0, 0644 },
		[JAILNS_ATTR_CAPABILITY] = { 0, 0, 0644 },
		[JAILNS_ATTR_VISIBILITY] = { 0, 0, 0644 },
		[JAILNS_ATTR_EXEC] =	{ 0, 0, 0644 },
		[JAILNS_ATTR_ROOT] =	{ 0, 0, 0644 },
		[JAILNS_ATTR_ID] =	{ 0, 0, 0444 },
		[JAILNS_ATTR_ISOLATION] = { 0, 0, 0644 },
	},
};

/* Protected by the exclusive hierarchy lock. */
static uint64_t jailns_next_id = 1;
static uint64_t jailns_next_proc_dom_id = 1;

static int
jailns_name_compare(const char *name, size_t namelen, const char *other)
{
	size_t otherlen;
	int cmp;

	otherlen = strlen(other);
	cmp = memcmp(name, other, MIN(namelen, otherlen));
	if (cmp != 0)
		return (cmp);
	return ((namelen > otherlen) - (namelen < otherlen));
}

static int
jailns_compare(struct jail_ns *left, struct jail_ns *right)
{
	return (jailns_name_compare(left->name, strlen(left->name),
	    right->name));
}

RB_PROTOTYPE_STATIC(jailns_children, jail_ns, sibling, jailns_compare);
RB_GENERATE_STATIC(jailns_children, jail_ns, sibling, jailns_compare);

static void	jailns_evict_cascade_unlock(struct jail_ns *);

void
jailns_lock_shared(void)
{
	lockmgr(&jailns_hierarchy_lock, LK_SHARED);
}

void
jailns_lock_exclusive(void)
{
	lockmgr(&jailns_hierarchy_lock, LK_EXCLUSIVE);
}

void
jailns_unlock(void)
{
	lockmgr(&jailns_hierarchy_lock, LK_RELEASE);
}

struct jail_ns *
jailns_root(void)
{
	return (&jailns_root_node);
}

void
jailns_proc_dom_hold(struct jailns_proc_dom *dom)
{
	if (dom != NULL)
		atomic_add_int(&dom->refs, 1);
}

void
jailns_proc_dom_drop(struct jailns_proc_dom *dom)
{
	struct jailns_proc_dom *next;

	while (dom != NULL) {
		KKASSERT(dom->refs > 0);
		if (atomic_fetchadd_int(&dom->refs, -1) != 1)
			return;
		next = dom->parent;
		kfree(dom, M_JAILNS);
		dom = next;
	}
}

void
jailns_hold(struct jail_ns *ns)
{
	refcount_acquire(&ns->refs);
}

static void
jailns_vis_hold(struct jailns_vis *vis)
{
	refcount_acquire(&vis->refs);
}

static void
jailns_vis_drop(struct jailns_vis *vis)
{
	struct jailns_vis *parent;

	while (vis != NULL && refcount_release(&vis->refs)) {
		parent = vis->parent;
		kfree(vis, M_JAILNS);
		vis = parent;
	}
}

void
jailns_drop(struct jail_ns *ns)
{
	struct jail_ns *parent;

	while (ns != NULL && refcount_release(&ns->refs)) {
		KKASSERT(ns != &jailns_root_node);
		KKASSERT(ns->dead);
		KKASSERT(RB_EMPTY(&ns->children));
		KKASSERT(LIST_EMPTY(&ns->procs));
		KKASSERT(SLIST_EMPTY(&ns->events.ki_note));
		KKASSERT(ns->local_prison == NULL && ns->eff_prison == NULL);
		KKASSERT(ns->init_proc == NULL && ns->init_reaper == NULL);
		jailns_vis_drop(ns->local_vis);
		jailns_vis_drop(ns->eff_vis);
		jailns_proc_dom_drop(ns->local_proc_dom);
		jailns_proc_dom_drop(ns->eff_proc_dom);
		if (ns->conf_ips != NULL)
			kfree(ns->conf_ips, M_JAILNS);
		if (ns->local_root_path != NULL)
			kfree(ns->local_root_path, M_JAILNS);
		parent = ns->parent;
		kfree(ns, M_JAILNS);
		ns = parent;
	}
}

uint64_t
jailns_id(const struct jail_ns *ns)
{
	return (ns->id);
}

struct jail_ns *
jailns_parent(const struct jail_ns *ns)
{
	return (ns->parent);
}

bool
jailns_is_dead(const struct jail_ns *ns)
{
	return (ns->dead != 0);
}

bool
jailns_is_root(const struct jail_ns *ns)
{
	return (ns == &jailns_root_node);
}

bool
jailns_is_within(const struct jail_ns *ns, const struct jail_ns *ancestor)
{
	if (ancestor == NULL)
		return (false);
	for (; ns != NULL; ns = ns->parent) {
		if (ns == ancestor)
			return (true);
	}
	return (false);
}

static struct jail_ns *
jailns_common_ancestor_locked(struct jail_ns *a, const struct jail_ns *b)
{
	while (!jailns_is_within(b, a))
		a = a->parent;
	return (a);
}

struct jail_ns *
jailns_intersect_ns(struct jail_ns *a, struct jail_ns *b)
{
	if (a == NULL || b == NULL)
		return (NULL);
	if (jailns_is_within(a, b))
		return (a);
	if (jailns_is_within(b, a))
		return (b);
	return (NULL);
}

struct jail_ns *
jailns_proc_ns(struct proc *p)
{
	struct jail_ns *ns;

	if (p == NULL)
		return (NULL);
	jailns_lock_shared();
	ns = p->p_ns;
	if (ns != NULL && !ns->dead)
		jailns_hold(ns);
	else
		ns = NULL;
	jailns_unlock();
	return (ns);
}

struct jail_ns *
jailns_curproc_ns(void)
{
	struct proc *p = curproc;
	struct jail_ns *ns;

	if (p == NULL)
		return (NULL);
	jailns_lock_shared();
	ns = p->p_ns;
	if (ns != NULL)
		jailns_hold(ns);
	jailns_unlock();
	return (ns);
}

bool
jailns_is_sealed(const struct jail_ns *ns)
{
	bool sealed;

	jailns_lock_shared();
	sealed = (ns->flags & JAILNS_F_SEALED) != 0;
	jailns_unlock();
	return (sealed);
}

void
jailns_set_evict_hook(jailns_evict_hook_t fn)
{
	lockmgr(&jailns_evict_lock, LK_EXCLUSIVE);
	jailns_evict_hook = fn;
	lockmgr(&jailns_evict_lock, LK_RELEASE);
}

void
jailns_set_appear_hook(jailns_appear_hook_t fn)
{
	lockmgr(&jailns_evict_lock, LK_EXCLUSIVE);
	jailns_appear_hook = fn;
	lockmgr(&jailns_evict_lock, LK_RELEASE);
}

void
jailns_set_path_hook(jailns_path_hook_t fn)
{
	lockmgr(&jailns_path_hook_lock, LK_EXCLUSIVE);
	jailns_path_hook = fn;
	lockmgr(&jailns_path_hook_lock, LK_RELEASE);
}

int
jailns_ns_path(struct jail_ns *ns, struct proc *caller, struct ucred *cred,
    char *buf, size_t bufsz)
{
	int error = ENOENT;

	if (ns == NULL || caller == NULL || bufsz == 0)
		return (ENOENT);
	lockmgr(&jailns_path_hook_lock, LK_SHARED);
	if (jailns_path_hook != NULL)
		error = jailns_path_hook(ns, caller, cred, buf, bufsz);
	lockmgr(&jailns_path_hook_lock, LK_RELEASE);
	return (error);
}

u_int
jailns_depth_locked(const struct jail_ns *ns)
{
	u_int depth = 0;

	while (ns != NULL) {
		++depth;
		ns = ns->parent;
	}
	return (depth);
}

int
jailns_relpath(struct jail_ns *ns, struct jail_ns *ancestor, char *buf,
    size_t bufsz)
{
	const struct jail_ns *cur;
	size_t total = 0, pos;
	int error = 0;

	if (bufsz == 0)
		return (ENAMETOOLONG);
	jailns_lock_shared();
	if (ns->dead || ancestor->dead) {
		error = ENOENT;
		goto out;
	}
	if (ns == ancestor) {
		buf[0] = '\0';
		goto out;
	}
	for (cur = ns; cur != NULL && cur != ancestor; cur = cur->parent) {
		size_t nlen = strlen(cur->name);

		if (nlen + 1 > bufsz - 1 - total) {
			error = ENAMETOOLONG;
			goto out;
		}
		total += nlen + 1;
	}
	if (cur != ancestor) {
		error = ENOENT;
		goto out;
	}
	pos = total;
	buf[pos] = '\0';
	for (cur = ns; cur != ancestor; cur = cur->parent) {
		size_t nlen = strlen(cur->name);

		pos -= nlen;
		bcopy(cur->name, buf + pos, nlen);
		buf[--pos] = '/';
	}
out:
	jailns_unlock();
	return (error);
}

static void
jailns_run_evict_hook(struct jail_ns *ns)
{
	lockmgr(&jailns_evict_lock, LK_SHARED);
	if (jailns_evict_hook != NULL)
		jailns_evict_hook(ns);
	lockmgr(&jailns_evict_lock, LK_RELEASE);
}

static void
jailns_run_appear_hook(void)
{
	lockmgr(&jailns_evict_lock, LK_SHARED);
	if (jailns_appear_hook != NULL)
		jailns_appear_hook();
	lockmgr(&jailns_evict_lock, LK_RELEASE);
}

static struct prison *
jailns_detach_prison_locked(struct jail_ns *ns)
{
	struct prison *pr;

	if (ns->local_prison != NULL) {
		pr = ns->local_prison;
		ns->local_prison = NULL;
		ns->eff_prison = NULL;
		prison_detach_ns(pr);
		return (pr);
	}
	if (ns->eff_prison != NULL) {
		pr = ns->eff_prison;
		ns->eff_prison = NULL;
		return (pr);
	}
	return (NULL);
}

static void
jailns_format_prison_host(const struct jail_ns *ns, int jid, char *buf,
    size_t bufsz)
{
	const char *p;

	if ((ns->conf_flags & JAILNS_CONF_F_HOST) != 0 &&
	    ns->conf_host[0] != '\0') {
		strlcpy(buf, ns->conf_host, bufsz);
		return;
	}
	if (ns->name[0] != '\0' && strlen(ns->name) < bufsz) {
		for (p = ns->name; *p != '\0'; ++p) {
			if ((u_char)*p <= 0x20 || (u_char)*p >= 0x7f ||
			    *p == '#')
				break;
		}
		if (*p == '\0') {
			strlcpy(buf, ns->name, bufsz);
			return;
		}
	}
	ksnprintf(buf, bufsz, "jail%d", jid);
}

static void
jailns_build_prison_ips(const struct sockaddr_storage *ips, u_int nips,
    struct iplist *list)
{
	struct jail_ip_storage *jip;
	u_int i;

	SLIST_INIT(list);
	for (i = nips; i > 0; --i) {
		jip = kmalloc(sizeof(*jip), M_PRISON, M_WAITOK | M_ZERO);
		jip->ip = ips[i - 1];
		SLIST_INSERT_HEAD(list, jip, entries);
	}
}

static void
jailns_sync_prison_conf_locked(struct jail_ns *ns, struct iplist *new_pr_ips,
    struct jail_ns *publish_ns, struct iplist *old_pr_ips)
{
	char hostbuf[MAXHOSTNAMELEN];

	jailns_format_prison_host(ns, ns->local_prison->pr_id, hostbuf,
	    sizeof(hostbuf));
	prison_config_apply(ns->local_prison, hostbuf, new_pr_ips,
	    ns->conf_caps_mask, ns->conf_caps_val, publish_ns, old_pr_ips);
}

const char *
jailns_name(const struct jail_ns *ns)
{
	return (ns->name);
}

uint64_t
jailns_dirgen(const struct jail_ns *ns)
{
	return (ns->dirgen);
}

struct jail_ns *
jailns_child_find(struct jail_ns *parent, const char *name, size_t namelen)
{
	struct jail_ns *child;
	int cmp;

	child = RB_ROOT(&parent->children);
	while (child != NULL) {
		cmp = jailns_name_compare(name, namelen, child->name);
		if (cmp == 0)
			return (child);
		child = cmp < 0 ? RB_LEFT(child, sibling) :
		    RB_RIGHT(child, sibling);
	}
	return (NULL);
}

struct jail_ns *
jailns_child_first(struct jail_ns *parent)
{
	return (RB_MIN(jailns_children, &parent->children));
}

struct jail_ns *
jailns_child_next(struct jail_ns *parent, struct jail_ns *child)
{
	return (RB_NEXT(jailns_children, &parent->children, child));
}

/* Whether ns or any ancestor had its init=1 process exit. */
static bool
jailns_any_init_dead(const struct jail_ns *ns)
{
	for (; ns != NULL; ns = ns->parent) {
		if ((ns->flags & JAILNS_F_INIT_DEAD) != 0)
			return (true);
	}
	return (false);
}

static int
jailns_seal_validate_locked(const struct jail_ns *ns)
{
	if ((ns->flags & JAILNS_F_SEALED) != 0)
		return (0);
	if ((ns->flags & JAILNS_F_HAS_ROOT) != 0 && ns->local_prison == NULL)
		return (EINVAL);
	if (ns->local_prison == NULL &&
	    ((ns->conf_flags & (JAILNS_CONF_F_HOST | JAILNS_CONF_F_IPV4 |
	    JAILNS_CONF_F_IPV6)) != 0 || ns->conf_caps_mask != 0))
		return (EINVAL);
	if ((ns->conf_flags & JAILNS_CONF_F_INIT) != 0 &&
	    ns->local_prison == NULL && (ns->local_iso & JAILNS_ISO_PROC) == 0)
		return (EINVAL);
	return (0);
}

static bool
jailns_ctrl_name_present_locked(const struct jail_ns *ns, const char *name,
    size_t namelen)
{
	if (namelen == 7)
		return (bcmp(name, "jail.id", 7) == 0 &&
		    jailns_id_present(ns));
	if (namelen == 9)
		return ((bcmp(name, "jail.exec", 9) == 0 &&
		    jailns_exec_present(ns)) ||
		    (bcmp(name, "jail.conf", 9) == 0 &&
		    jailns_conf_present(ns)) ||
		    (bcmp(name, "jail.root", 9) == 0 &&
		    (ns->flags & JAILNS_F_HAS_ROOT) != 0));
	if (namelen == 14)
		return (bcmp(name, "jail.isolation", 14) == 0 &&
		    jailns_iso_present(ns));
	if (namelen == 15)
		return ((bcmp(name, "jail.capability", 15) == 0 &&
		    jailns_cap_present(ns)) ||
		    (bcmp(name, "jail.visibility", 15) == 0 &&
		    jailns_vis_present(ns)));
	return (false);
}

int
jailns_create(struct jail_ns *parent, const char *name, size_t namelen,
    uid_t uid, gid_t gid, mode_t mode, struct jail_ns **childp)
{
	struct jail_ns *child;
	u_int slot;
	int error;

	if (namelen == 0)
		return (EINVAL);
	if (namelen > NAME_MAX)
		return (ENAMETOOLONG);
	child = kmalloc(sizeof(*child), M_JAILNS, M_WAITOK | M_ZERO);
	RB_INIT(&child->children);
	LIST_INIT(&child->procs);
	bcopy(name, child->name, namelen);
	child->name[namelen] = '\0';
	child->refs = 2;	/* registration and caller */
	for (slot = 0; slot < JAILNS_ATTR_COUNT; ++slot) {
		child->attrs[slot].uid = uid;
		child->attrs[slot].gid = gid;
		child->attrs[slot].mode = jailns_default_modes[slot];
	}
	child->attrs[JAILNS_ATTR_DIR].mode = mode & ALLPERMS;

	jailns_lock_exclusive();
	if (parent->dead) {
		error = ENOENT;
	} else if (jailns_any_init_dead(parent)) {
		error = ESHUTDOWN;
	} else if (jailns_child_find(parent, name, namelen) != NULL ||
	    jailns_ctrl_name_present_locked(parent, name, namelen)) {
		error = EEXIST;
	} else if ((error = jailns_seal_validate_locked(parent)) != 0) {
		/* invalid staged jail.conf or empty jail.root on parent */
	} else {
		child->id = jailns_next_id++;
		child->parent = parent;
		child->eff_caps = parent->eff_caps;
		if (parent->eff_vis != NULL) {
			jailns_vis_hold(parent->eff_vis);
			child->eff_vis = parent->eff_vis;
		}
		if (parent->eff_prison != NULL) {
			prison_hold(parent->eff_prison);
			child->eff_prison = parent->eff_prison;
		}
		child->eff_iso = parent->eff_iso;
		if (parent->eff_proc_dom != NULL) {
			jailns_proc_dom_hold(parent->eff_proc_dom);
			child->eff_proc_dom = parent->eff_proc_dom;
		}
		child->eff_init_ns = parent->eff_init_ns;
		jailns_hold(parent);
		RB_INSERT(jailns_children, &parent->children, child);
		parent->flags |= JAILNS_F_SEALED;
		++parent->dirgen;
		error = 0;
	}
	jailns_unlock();

	if (error != 0) {
		kfree(child, M_JAILNS);
		return (error);
	}
	*childp = child;
	return (0);
}

int
jailns_destroy(struct jail_ns *parent, const char *name, size_t namelen,
    struct jail_ns *expected, struct jail_ns **childp)
{
	struct jail_ns *child;
	struct prison *detached_pr = NULL;
	int error;

	jailns_lock_exclusive();
	child = NULL;
	if (parent->dead) {
		error = ENOENT;
	} else if ((child = jailns_child_find(parent, name, namelen)) == NULL ||
	    (expected != NULL && child != expected)) {
		error = ENOENT;
	} else if (!RB_EMPTY(&child->children) || !LIST_EMPTY(&child->procs) ||
	    child->pins != 0) {
		error = EBUSY;
	} else {
		KKASSERT(child->nlive == 0);
		detached_pr = jailns_detach_prison_locked(child);
		RB_REMOVE(jailns_children, &parent->children, child);
		child->dead = 1;
		++parent->dirgen;
		error = 0;
	}
	jailns_evict_cascade_unlock(error == 0 ? parent : NULL);

	if (detached_pr != NULL)
		prison_free(detached_pr);
	if (error == 0) {
		KNOTE(&child->events.ki_note, NOTE_DELETE);
		*childp = child;
	}
	return (error);
}

int
jailns_lookup_and_pin(const char *path, struct jail_ns **nsp)
{
	struct jail_ns *cur;
	const char *p;
	const char *end;
	size_t len;
	int error;

	if (path == NULL || path[0] != '/')
		return (EINVAL);

	jailns_lock_exclusive();
	cur = &jailns_root_node;
	p = path;
	error = 0;
	while (*p != '\0') {
		while (*p == '/')
			++p;
		if (*p == '\0')
			break;
		end = p;
		while (*end != '\0' && *end != '/')
			++end;
		len = (size_t)(end - p);
		if ((len == 1 && p[0] == '.') ||
		    (len == 2 && p[0] == '.' && p[1] == '.')) {
			error = EINVAL;
			break;
		}
		cur = jailns_child_find(cur, p, len);
		if (cur == NULL || cur->dead) {
			error = ENOENT;
			break;
		}
		p = end;
	}
	if (error == 0) {
		jailns_hold(cur);
		++cur->pins;
		*nsp = cur;
	}
	jailns_unlock();
	return (error);
}

void
jailns_unpin(struct jail_ns *ns)
{
	jailns_lock_exclusive();
	KKASSERT(ns->pins > 0);
	--ns->pins;
	jailns_evict_cascade_unlock(ns->pins == 0 ? ns : NULL);
	jailns_drop(ns);
}

int
jailns_getattr(struct jail_ns *ns, u_int slot, struct jailns_attr *attrp)
{
	KKASSERT(slot < JAILNS_ATTR_COUNT);
	jailns_lock_shared();
	*attrp = ns->attrs[slot];
	jailns_unlock();
	return (0);
}

int
jailns_setattr(struct jail_ns *ns, u_int slot, struct vnode *vp,
    uid_t uid, gid_t gid, mode_t mode, struct ucred *cred)
{
	struct jailns_attr *attr;
	struct jailns_attr updated;
	int error;

	KKASSERT(slot < JAILNS_ATTR_COUNT);
	jailns_lock_exclusive();
	if (ns->dead) {
		jailns_unlock();
		return (ENOENT);
	}
	attr = &ns->attrs[slot];
	updated = *attr;
	error = 0;
	if (uid != (uid_t)VNOVAL || gid != (gid_t)VNOVAL) {
		error = vop_helper_chown(vp, uid, gid, cred,
		    &updated.uid, &updated.gid, &updated.mode);
	}
	if (error == 0 && mode != (mode_t)VNOVAL) {
		error = vop_helper_chmod(vp, mode, cred,
		    updated.uid, updated.gid, &updated.mode);
	}
	if (error == 0)
		*attr = updated;
	jailns_unlock();
	return (error);
}

uint64_t
jailns_ctrl_gen(struct jail_ns *ns, u_int slot)
{
	uint64_t gen;

	KKASSERT(slot < JAILNS_ATTR_COUNT);
	jailns_lock_shared();
	gen = ns->ctrl_gen[slot];
	jailns_unlock();
	return (gen);
}

/* Deferred KNOTE/eviction list so notifications never run under locks. */
#define JAILNS_NOTIFY_INLINE	32

struct jailns_notify_item {
	struct jail_ns	*ns;
	struct prison	*detached_pr;
	long		 hint;
	bool		 evicted;
};

struct jailns_notify {
	struct jailns_notify_item	*items;
	struct jailns_notify_item	 inline_items[JAILNS_NOTIFY_INLINE];
	u_int				 count;
	u_int				 capacity;
};

static void
jailns_notify_init(struct jailns_notify *n)
{
	n->items = n->inline_items;
	n->count = 0;
	n->capacity = JAILNS_NOTIFY_INLINE;
}

static u_int
jailns_depth(const struct jail_ns *ns)
{
	u_int depth = 0;

	for (; ns != NULL; ns = ns->parent)
		++depth;
	return (depth);
}

static void
jailns_notify_reserve(struct jailns_notify *n, u_int needed)
{
	KKASSERT(n->count == 0);
	if (needed <= n->capacity)
		return;
	if (n->items != n->inline_items)
		kfree(n->items, M_JAILNS);
	n->items = kmalloc(sizeof(*n->items) * needed, M_JAILNS, M_WAITOK);
	n->capacity = needed;
}

static void
jailns_notify_push(struct jailns_notify *n, struct jail_ns *ns)
{
	KKASSERT(n->count < n->capacity);
	jailns_hold(ns);
	n->items[n->count].ns = ns;
	n->items[n->count].detached_pr = NULL;
	n->items[n->count].hint = NOTE_WRITE;
	n->items[n->count].evicted = false;
	++n->count;
}

static void
jailns_notify_push_evict(struct jailns_notify *n, struct jail_ns *ns,
    struct prison *detached_pr)
{
	KKASSERT(n->count < n->capacity);
	/* Takes ownership of the tree registration reference on ns. */
	n->items[n->count].ns = ns;
	n->items[n->count].detached_pr = detached_pr;
	n->items[n->count].hint = NOTE_DELETE;
	n->items[n->count].evicted = true;
	++n->count;
}

static void
jailns_evict_transient_locked(struct jail_ns *ns, struct jail_ns *stop,
    struct jailns_notify *notify)
{
	struct jail_ns *parent;
	struct prison *detached_pr;

	if (notify == NULL)
		return;
	while (ns != stop && ns != NULL && ns != &jailns_root_node) {
		if (ns->dead ||
		    (ns->flags & (JAILNS_F_TRANSIENT | JAILNS_F_WAS_POPULATED)) !=
		    (JAILNS_F_TRANSIENT | JAILNS_F_WAS_POPULATED) ||
		    ns->nlive != 0 || ns->pins != 0 ||
		    !RB_EMPTY(&ns->children) || !LIST_EMPTY(&ns->procs))
			break;
		detached_pr = jailns_detach_prison_locked(ns);
		parent = ns->parent;
		RB_REMOVE(jailns_children, &parent->children, ns);
		ns->dead = 1;
		++parent->dirgen;
		jailns_notify_push_evict(notify, ns, detached_pr);
		ns = parent;
	}
}

static void
jailns_notify_flush(struct jailns_notify *n)
{
	struct jail_ns *ns;
	u_int i;

	for (i = 0; i < n->count; ++i) {
		ns = n->items[i].ns;
		KNOTE(&ns->events.ki_note, n->items[i].hint);
		if (n->items[i].evicted)
			jailns_run_evict_hook(ns);
		if (n->items[i].detached_pr != NULL)
			prison_free(n->items[i].detached_pr);
		jailns_drop(ns);
	}
	if (n->items != n->inline_items)
		kfree(n->items, M_JAILNS);
}

static void
jailns_evict_cascade_unlock(struct jail_ns *start)
{
	struct jailns_notify notify;

	jailns_notify_init(&notify);
	if (start != NULL) {
		jailns_notify_reserve(&notify, jailns_depth(start));
		jailns_evict_transient_locked(start, NULL, &notify);
	}
	jailns_unlock();
	jailns_notify_flush(&notify);
}

/* Whether cred has write permission on the given attribute slot. */
static bool
jailns_attr_can_write(const struct jailns_attr *attr, struct ucred *cred)
{
	if (cred->cr_uid == 0)
		return (true);
	if (cred->cr_uid == attr->uid)
		return ((attr->mode & S_IWUSR) != 0);
	if (cred->cr_gid == attr->gid || groupmember(attr->gid, cred))
		return ((attr->mode & S_IWGRP) != 0);
	return ((attr->mode & S_IWOTH) != 0);
}

/* Whether ns or any ancestor is currently closed by jail.kill. */
static bool
jailns_any_closed(const struct jail_ns *ns)
{
	for (; ns != NULL; ns = ns->parent) {
		if (ns->closed != 0)
			return (true);
	}
	return (false);
}

/* Caller holds the hierarchy lock; true when a and b share security env. */
static bool
jailns_env_equal_locked(const struct jail_ns *a, const struct jail_ns *b)
{
	return (a->eff_prison == b->eff_prison &&
	    a->eff_vis == b->eff_vis &&
	    a->eff_iso == b->eff_iso &&
	    a->eff_proc_dom == b->eff_proc_dom &&
	    bcmp(&a->eff_caps, &b->eff_caps, sizeof(a->eff_caps)) == 0);
}

static void
jailns_nlive_add(struct jail_ns *ns, struct jail_ns *stop,
    struct jailns_notify *notify)
{
	for (; ns != stop; ns = ns->parent) {
		ns->flags |= JAILNS_F_WAS_POPULATED;
		if (ns->nlive++ == 0 && notify != NULL)
			jailns_notify_push(notify, ns);
	}
}

static void
jailns_nlive_sub(struct jail_ns *ns, struct jail_ns *stop,
    struct jailns_notify *notify)
{
	struct jail_ns *cur;

	for (cur = ns; cur != stop; cur = cur->parent) {
		KKASSERT(cur->nlive > 0);
		if (--cur->nlive != 0)
			continue;
		cur->closed = 0;
		if (notify != NULL)
			jailns_notify_push(notify, cur);
	}
	jailns_evict_transient_locked(ns, stop, notify);
}

void
jailns_proc_init0(struct proc *p)
{
	struct jail_ns *root = &jailns_root_node;

	KKASSERT(p->p_ns == NULL);
	jailns_hold(root);
	p->p_ns = root;
	LIST_INSERT_HEAD(&root->procs, p, p_nslink);
	jailns_nlive_add(root, NULL, NULL);
}

bool
jailns_proc_fork_blocked(struct proc *parent)
{
	bool blocked;

	if (parent->p_flags & P_WEXIT)
		return (true);
	jailns_lock_shared();
	blocked = parent->p_ns == NULL || jailns_any_closed(parent->p_ns) ||
	    jailns_any_init_dead(parent->p_ns);
	jailns_unlock();
	return (blocked);
}

void
jailns_proc_fork(struct proc *parent, struct proc *child)
{
	struct jail_ns *ns;
	bool should_kill;

	jailns_lock_exclusive();
	ns = parent->p_ns;
	KKASSERT(ns != NULL);
	if ((parent->p_flags & P_WEXIT) != 0 || ns->dead) {
		ns = &jailns_root_node;
		should_kill = true;
	} else {
		should_kill = jailns_any_closed(ns) ||
		    jailns_any_init_dead(ns);
	}
	jailns_hold(ns);
	child->p_ns = ns;
	spin_lock(&parent->p_spin);
	if (parent->p_vis != NULL) {
		jailns_vis_hold(parent->p_vis);
		child->p_vis = parent->p_vis;
	}
	spin_unlock(&parent->p_spin);
	LIST_INSERT_HEAD(&ns->procs, child, p_nslink);
	/* Parent (or proc0 for root) already keeps ns populated. */
	jailns_nlive_add(ns, NULL, NULL);
	jailns_unlock();

	if (should_kill)
		ksignal(child, SIGKILL);
}

void
jailns_proc_exec(struct proc *p)
{
	bool should_kill;

	jailns_lock_shared();
	should_kill = p->p_ns != NULL && (jailns_any_closed(p->p_ns) ||
	    jailns_any_init_dead(p->p_ns));
	jailns_unlock();
	if (should_kill)
		ksignal(p, SIGKILL);
}

void
jailns_proc_exit(struct proc *p)
{
	struct jailns_notify notify;
	struct jail_ns *ns, *exec_ns, *init_ns, *kill_init_ns = NULL;
	struct sysreaper *dead_reaper = NULL;

	KKASSERT(p->p_flags & P_WEXIT);
	jailns_notify_init(&notify);
	jailns_lock_exclusive();
	ns = p->p_ns;
	KKASSERT(ns != NULL);
	exec_ns = p->p_exec_ns;
	p->p_exec_ns = NULL;
	init_ns = ns->eff_init_ns;
	if (init_ns != NULL && init_ns->init_proc == p) {
		init_ns->init_proc = NULL;
		init_ns->flags |= JAILNS_F_INIT_DEAD;
		dead_reaper = init_ns->init_reaper;
		init_ns->init_reaper = NULL;
	} else {
		init_ns = NULL;
	}
	jailns_notify_reserve(&notify, 2 * jailns_depth(ns));
	LIST_REMOVE(p, p_nslink);
	jailns_nlive_sub(ns, NULL, &notify);
	if (init_ns != NULL && init_ns->nlive > 0) {
		init_ns->closed = 1;
		jailns_hold(init_ns);
		kill_init_ns = init_ns;
	}
	jailns_unlock();
	if (dead_reaper != NULL)
		reaper_drop(dead_reaper);
	if (kill_init_ns != NULL) {
		jailns_kill(kill_init_ns);
		jailns_drop(kill_init_ns);
	}
	if (exec_ns != NULL)
		jailns_drop(exec_ns);
	jailns_notify_flush(&notify);
}

void
jailns_proc_reap(struct proc *p)
{
	struct jailns_vis *vis = p->p_vis;
	struct jail_ns *ns = p->p_ns;
	struct jail_ns *exec_ns = p->p_exec_ns;

	p->p_vis = NULL;
	p->p_ns = NULL;
	p->p_exec_ns = NULL;
	if (vis != NULL)
		jailns_vis_drop(vis);
	if (exec_ns != NULL)
		jailns_drop(exec_ns);
	if (ns != NULL)
		jailns_drop(ns);
}

static bool
jailns_caps_nonempty(const __syscaps_t *caps)
{
	int i;

	for (i = 0; i < __SYSCAP_NUMELMS; ++i) {
		if (caps->caps[i] != 0)
			return (true);
	}
	return (false);
}

bool
jailns_exec_present(const struct jail_ns *ns)
{
	if (ns == &jailns_root_node)
		return (false);
	return (ns->local_prison != NULL ||
	    ns->local_iso != 0 ||
	    (ns->flags & JAILNS_F_HAS_VIS) != 0 ||
	    jailns_caps_nonempty(&ns->local_caps));
}

bool
jailns_exec_is_armed(const struct jail_ns *ns)
{
	struct proc *p = curproc;
	bool armed;

	if (p == NULL)
		return (false);
	jailns_lock_shared();
	armed = (p->p_exec_ns == ns);
	jailns_unlock();
	return (armed);
}

int
jailns_exec_set(struct jail_ns *ns, bool arm, struct ucred *cred,
    pid_t caller_pid, uint64_t caller_forkid, struct jail_ns *writer_ns)
{
	struct proc *p = curproc;
	struct jail_ns *old_exec = NULL;
	int error;

	if (p == NULL)
		return (EPERM);
	if (caller_pid != p->p_pid || caller_forkid != p->p_forkid)
		return (EPERM);

	jailns_lock_exclusive();
	if (!arm && p->p_exec_ns == ns) {
		old_exec = p->p_exec_ns;
		p->p_exec_ns = NULL;
		error = 0;
	} else if (ns->dead || !jailns_exec_present(ns)) {
		error = ENOENT;
	} else if (!jailns_attr_can_write(&ns->attrs[JAILNS_ATTR_EXEC], cred)) {
		error = EACCES;
	} else if (!arm) {
		error = 0;
	} else if (p->p_ns == NULL || (p->p_flags & P_WEXIT) != 0) {
		error = ESRCH;
	} else if (!jailns_is_within(ns, writer_ns) ||
	    !jailns_is_within(ns, p->p_ns)) {
		error = EPERM;
	} else if (jailns_any_init_dead(p->p_ns) || jailns_any_init_dead(ns)) {
		error = ESHUTDOWN;
	} else if (jailns_any_closed(p->p_ns) || jailns_any_closed(ns)) {
		error = EBUSY;
	} else {
		old_exec = p->p_exec_ns;
		jailns_hold(ns);
		p->p_exec_ns = ns;
		error = 0;
	}
	jailns_unlock();

	jailns_drop(old_exec);
	return (error);
}

static void
jailns_apply_caps(const __syscaps_t *base, const __syscaps_t *ns_caps,
    __syscaps_t *out)
{
	__syscapelm_t ns_any = 0;
	int i;

	for (i = 0; i < __SYSCAP_NUMELMS; ++i) {
		out->caps[i] = base->caps[i] | ns_caps->caps[i];
		if (ns_caps->caps[i] != 0)
			ns_any = (__syscapelm_t)__SYSCAP_ALL <<
			    __SYSCAP_SHIFT(SYSCAP_ANY);
	}
	out->caps[0] |= ns_any;
}

static int
jailns_init_check_path_locked(struct proc *p, struct jail_ns *target,
    struct jail_ns **become_nsp, struct jail_ns **join_nsp)
{
	struct jail_ns *cur, *become = NULL, *join = NULL;
	u_int unstarted = 0;

	if (become_nsp != NULL)
		*become_nsp = NULL;
	if (join_nsp != NULL)
		*join_nsp = NULL;
	if (jailns_any_init_dead(p->p_ns) || jailns_any_init_dead(target))
		return (ESHUTDOWN);
	for (cur = target; cur != NULL && cur != p->p_ns; cur = cur->parent) {
		if ((cur->conf_flags & JAILNS_CONF_F_INIT) == 0)
			continue;
		if (cur->init_proc == NULL) {
			if (join != NULL || ++unstarted > 1)
				return (EINVAL);
			become = cur;
		} else if (join == NULL) {
			join = cur;
		}
	}
	if (become != NULL)
		join = NULL;
	if (become != NULL || join != NULL) {
		struct sysreaper *target_reap = NULL;

		if (p->p_reaper != NULL && p->p_reaper->p == p)
			return (EPERM);
		if (become != NULL) {
			struct jail_ns *pinit = become->parent != NULL ?
			    become->parent->eff_init_ns : NULL;
			if (pinit != NULL)
				target_reap = pinit->init_reaper;
		} else {
			target_reap = join->init_reaper;
		}
		if (target_reap != NULL && target_reap != p->p_reaper) {
			if (!LIST_EMPTY(&p->p_children))
				return (EBUSY);
			if (!reaper_is_descendant(target_reap, p))
				return (EPERM);
		}
	}
	if (become_nsp != NULL)
		*become_nsp = become;
	if (join_nsp != NULL)
		*join_nsp = join;
	return (0);
}

static void
jailns_init_apply_locked(struct proc *p, struct jail_ns *become_ns,
    struct jail_ns *join_ns, struct sysreaper **new_reapp,
    struct sysreaper **old_reapp)
{
	struct sysreaper *reap;

	if (become_ns != NULL) {
		struct jail_ns *parent_init = become_ns->parent != NULL ?
		    become_ns->parent->eff_init_ns : NULL;
		struct sysreaper *parent_reap = parent_init != NULL ?
		    parent_init->init_reaper : NULL;

		reap = *new_reapp;
		*new_reapp = NULL;
		KKASSERT(reap != NULL);
		KKASSERT(become_ns->init_proc == NULL &&
		    become_ns->init_reaper == NULL);
		*old_reapp = reaper_init_jailns(p, reap, parent_reap);
		become_ns->init_proc = p;
		become_ns->init_reaper = reap;
	} else if (join_ns != NULL) {
		KKASSERT(join_ns->init_reaper != NULL);
		*old_reapp = reaper_attach_jailns(p, join_ns->init_reaper);
	}
}

static int
jailns_exec_validate_locked(struct proc *p, struct jail_ns *ns,
    struct jail_ns **become_nsp, struct jail_ns **join_nsp)
{
	int error;

	if (ns->dead || !jailns_exec_present(ns))
		return (ENOENT);
	if (p->p_ns == NULL || !jailns_is_within(ns, p->p_ns))
		return (EPERM);
	if (jailns_any_init_dead(p->p_ns) || jailns_any_init_dead(ns))
		return (ESHUTDOWN);
	if (jailns_any_closed(p->p_ns) || jailns_any_closed(ns))
		return (EBUSY);
	error = jailns_seal_validate_locked(ns);
	if (error != 0)
		return (error);
	return (jailns_init_check_path_locked(p, ns, become_nsp, join_nsp));
}

int
jailns_exec_prepare(struct proc *p, bool is_fexec, struct jail_ns **exec_nsp,
    struct jailns_vis **exec_visp, struct prison **exec_prp,
    struct nchandle *exec_rootp)
{
	struct thread *td = curthread;
	struct jail_ns *ns;
	struct jailns_vis *vis = NULL;
	struct prison *pr = NULL;
	struct vnode *vp;
	int error;

	*exec_nsp = NULL;
	*exec_visp = NULL;
	*exec_prp = NULL;
	bzero(exec_rootp, sizeof(*exec_rootp));
	jailns_lock_shared();
	ns = p->p_exec_ns;
	if (ns == NULL) {
		jailns_unlock();
		return (0);
	}
	lwkt_gettoken_shared(&p->p_token);
	error = jailns_exec_validate_locked(p, ns, NULL, NULL);
	lwkt_reltoken(&p->p_token);
	if (error == 0) {
		jailns_hold(ns);
		vis = ns->eff_vis;
		if (vis != NULL)
			jailns_vis_hold(vis);
		pr = ns->eff_prison;
		if (pr != NULL)
			prison_hold(pr);
	}
	jailns_unlock();
	if (error != 0)
		return (error);

	if (pr != NULL && pr != td->td_ucred->cr_prison) {
		if (is_fexec || jailns_vis_active(td)) {
			error = EPERM;
		} else if ((error = caps_priv_check_td(td,
		    SYSCAP_NOJAIL_ATTACH)) == 0 &&
		    (error = caps_priv_check_td(td,
		    SYSCAP_NOVFS_CHROOT)) == 0 &&
		    (error = kern_chroot_check_vdir_fds(td, true, true)) == 0) {
			prison_copy_root(pr, exec_rootp);
			error = kern_chroot_getvp(exec_rootp, td->td_ucred,
			    &vp);
			if (error == 0)
				vrele(vp);
		}
		if (error != 0) {
			if (exec_rootp->ncp != NULL)
				cache_drop(exec_rootp);
			prison_free(pr);
			jailns_vis_drop(vis);
			jailns_drop(ns);
			return (error);
		}
	}
	*exec_nsp = ns;
	*exec_visp = vis;
	*exec_prp = pr;
	return (0);
}

void
jailns_exec_cleanup(struct lwp *lp, struct jail_ns *exec_ns,
    struct jailns_vis *exec_vis, struct prison *exec_pr,
    struct nchandle *exec_root)
{
	lp->lwp_exec_vis = NULL;
	lp->lwp_exec_root = NULL;
	if (exec_root->ncp != NULL)
		cache_drop(exec_root);
	if (exec_pr != NULL)
		prison_free(exec_pr);
	jailns_vis_drop(exec_vis);
	jailns_drop(exec_ns);
}

bool
jailns_exec_nosuid(struct proc *p, struct jail_ns *exec_ns)
{
	bool restricted;

	if (p->p_ucred->cr_uid == 0)
		return (false);
	if (exec_ns != NULL)
		return (true);
	jailns_lock_shared();
	restricted = (p->p_ns != NULL &&
	    (p->p_ns->eff_vis != NULL ||
	    p->p_ns->eff_iso != 0 ||
	    jailns_caps_nonempty(&p->p_ns->eff_caps)));
	jailns_unlock();
	return (restricted);
}

int
jailns_proc_exec_commit(struct proc *p, struct jail_ns *exec_ns,
    struct jailns_vis *exec_vis, struct prison *exec_pr,
    struct nchandle *exec_root)
{
	struct jailns_notify notify;
	struct jailns_fd_root newfr, oldfr;
	struct jail_ns *old_ns = NULL, *old_exec = NULL;
	struct jail_ns *become_ns = NULL, *join_ns = NULL;
	struct jailns_vis *old_vis = NULL;
	struct sysreaper *new_reap = NULL, *old_reap = NULL;
	struct ucred *newcr, *oldcr = NULL, *old_tdcr = NULL;
	__syscaps_t desired_caps;
	bool entering_jail = (exec_root->ncp != NULL);
	bool need_cred;
	int error;

	KKASSERT(p == curproc);
	if (exec_ns == NULL)
		return (p->p_exec_ns != NULL ? EAGAIN : 0);

	bzero(&newfr, sizeof(newfr));
	bzero(&oldfr, sizeof(oldfr));
	if (entering_jail) {
		error = kern_chroot_check_vdir_fds(curthread, false, true);
		if (error != 0)
			return (error);
		error = jailns_fd_root_prep(exec_root, curthread->td_ucred,
		    true, &newfr);
		if (error != 0)
			return (error);
	}

	jailns_notify_init(&notify);
	jailns_notify_reserve(&notify, jailns_depth(exec_ns));
	newcr = crget();
retry:
	jailns_lock_exclusive();
	if (p->p_exec_ns != exec_ns || exec_ns->eff_vis != exec_vis ||
	    exec_ns->eff_prison != exec_pr ||
	    (entering_jail && (exec_pr == NULL ||
	    p->p_ucred->cr_prison != NULL ||
	    !prison_root_matches(exec_pr, exec_root)))) {
		error = EAGAIN;
	} else {
		error = jailns_exec_validate_locked(p, exec_ns, &become_ns,
		    &join_ns);
		if (error == 0 && become_ns != NULL && new_reap == NULL) {
			jailns_unlock();
			new_reap = reaper_alloc();
			goto retry;
		}
	}
	if (error == 0) {
		jailns_apply_caps(&p->p_ucred->cr_caps, &exec_ns->eff_caps,
		    &desired_caps);
		if (entering_jail) {
			desired_caps.caps[0] |= (__syscapelm_t)__SYSCAP_ALL <<
			    __SYSCAP_SHIFT(SYSCAP_ANY);
			desired_caps.caps[__SYSCAP_INDEX(SYSCAP_RESTRICTEDROOT)]
			    |= (__syscapelm_t)__SYSCAP_ALL <<
			    __SYSCAP_SHIFT(SYSCAP_RESTRICTEDROOT);
		}
		need_cred = entering_jail ||
		    p->p_ucred->cr_proc_dom != exec_ns->eff_proc_dom ||
		    (bcmp(&p->p_ucred->cr_caps, &desired_caps,
		    sizeof(desired_caps)) != 0);
		if (need_cred) {
			*newcr = *p->p_ucred;
			uihold(newcr->cr_uidinfo);
			uihold(newcr->cr_ruidinfo);
			if (entering_jail) {
				newcr->cr_prison = exec_pr;
				prison_hold(exec_pr);
			} else if (jailed(newcr)) {
				prison_hold(newcr->cr_prison);
			}
			newcr->cr_proc_dom = exec_ns->eff_proc_dom;
			jailns_proc_dom_hold(newcr->cr_proc_dom);
			newcr->cr_ref = 1;
			newcr->cr_caps = desired_caps;
		}
		if (entering_jail) {
			jailns_fd_root_swap_locked(p, &newfr, &oldfr);
			p->p_flags |= P_JAILED;
		}
		if (need_cred || p->p_vis != exec_vis) {
			if (p->p_vis != exec_vis && exec_vis != NULL)
				jailns_vis_hold(exec_vis);
			spin_lock(&p->p_spin);
			if (need_cred) {
				oldcr = p->p_ucred;
				p->p_ucred = newcr;
				old_tdcr = curthread->td_ucred;
				curthread->td_ucred = crhold(newcr);
				newcr = NULL;
			}
			if (p->p_vis != exec_vis) {
				old_vis = p->p_vis;
				p->p_vis = exec_vis;
			}
			spin_unlock(&p->p_spin);
		}
		jailns_init_apply_locked(p, become_ns, join_ns, &new_reap,
		    &old_reap);
		exec_ns->flags |= JAILNS_F_SEALED;
		if (p->p_ns != exec_ns) {
			old_ns = p->p_ns;
			LIST_REMOVE(p, p_nslink);
			LIST_INSERT_HEAD(&exec_ns->procs, p, p_nslink);
			jailns_hold(exec_ns);
			p->p_ns = exec_ns;
			jailns_nlive_add(exec_ns, old_ns, &notify);
		}
		old_exec = p->p_exec_ns;
		p->p_exec_ns = NULL;
	}
	jailns_unlock();

	reaper_free_unused(new_reap);
	if (old_reap != NULL)
		reaper_drop(old_reap);
	jailns_fd_root_drop(&newfr);
	jailns_fd_root_drop(&oldfr);
	if (newcr != NULL)
		crfree(newcr);
	if (oldcr != NULL)
		crfree(oldcr);
	if (old_tdcr != NULL)
		crfree(old_tdcr);
	jailns_vis_drop(old_vis);
	jailns_notify_flush(&notify);
	jailns_drop(old_ns);
	jailns_drop(old_exec);
	return (error);
}

/*
 * Processes only move down the tree.  For compatibility, jail(2) and
 * jail_attach(2) may also enter the children of kern.jailns.legacy_parent
 * from anywhere, unless this would leave a process isolation domain.
 * Other restrictions are either part of the credentials, which are kept,
 * or rule out both system calls.
 */
static bool
jailns_legacy_allowed_locked(const struct proc *p)
{
	return (p->p_ns->eff_iso == 0 && p->p_ucred->cr_proc_dom == NULL);
}

/* Returns a copy of kern.jailns.legacy_parent, to be freed by the caller. */
static char *
jailns_legacy_path(void)
{
	char *path;

	path = kmalloc(MAXPATHLEN, M_JAILNS, M_WAITOK);
	lockmgr(&jailns_legacy_lock, LK_SHARED);
	strlcpy(path, jailns_legacy_parent, MAXPATHLEN);
	lockmgr(&jailns_legacy_lock, LK_RELEASE);
	return (path);
}

/* Whether ns is a direct child of the namespace at path. */
static bool
jailns_is_child_of_path_locked(const struct jail_ns *ns, const char *path)
{
	struct jail_ns *cur = &jailns_root_node;
	const char *s, *e;

	for (s = path; *s != '\0'; s = e) {
		while (*s == '/')
			++s;
		for (e = s; *e != '\0' && *e != '/'; ++e)
			;
		if (e == s)
			break;
		cur = jailns_child_find(cur, s, (size_t)(e - s));
		if (cur == NULL)
			return (false);
	}
	return (ns->parent == cur);
}

static int
jailns_jail_enter_prep(struct prison *pr, struct nchandle *root_nch,
    struct jailns_fd_root *newfr)
{
	struct thread *td = curthread;
	struct proc *p = td->td_proc;
	int error = 0;

	if (p == NULL || jailns_vis_active(td))
		return (EPERM);
	if (p->p_nthreads > 1)
		return (EINVAL);
	lwkt_gettoken(&p->p_token);
	if (p->p_fd->fd_refcnt > 1) {
		struct filedesc *fds;

		error = fdcopy(p, &fds);
		if (error == 0)
			fdfree(p, fds);
	}
	lwkt_reltoken(&p->p_token);
	if (error != 0)
		return (error);
	error = kern_chroot_check_vdir_fds(td, false, true);
	if (error != 0)
		return (error);
	prison_copy_root(pr, root_nch);
	error = jailns_fd_root_prep(root_nch, td->td_ucred, true, newfr);
	if (error != 0)
		cache_drop(root_nch);
	return (error);
}

static void
jailns_jail_enter_commit_locked(struct proc *p, struct jail_ns *ns,
    struct prison *pr, struct jailns_fd_root *newfr,
    struct jailns_fd_root *oldfr, struct ucred **newcrp,
    struct ucred **oldcrp, struct ucred **old_tdcrp,
    struct jailns_vis **old_visp, struct jail_ns **old_nsp,
    struct jail_ns **old_execp, struct jailns_notify *notify)
{
	struct ucred *newcr = *newcrp;
	struct jailns_vis *vis = ns->eff_vis;
	struct jail_ns *top;
	__syscaps_t desired_caps;

	jailns_apply_caps(&p->p_ucred->cr_caps, &ns->eff_caps, &desired_caps);
	desired_caps.caps[0] |= (__syscapelm_t)__SYSCAP_ALL <<
	    __SYSCAP_SHIFT(SYSCAP_ANY);
	desired_caps.caps[__SYSCAP_INDEX(SYSCAP_RESTRICTEDROOT)] |=
	    (__syscapelm_t)__SYSCAP_ALL <<
	    __SYSCAP_SHIFT(SYSCAP_RESTRICTEDROOT);
	*newcr = *p->p_ucred;
	uihold(newcr->cr_uidinfo);
	uihold(newcr->cr_ruidinfo);
	newcr->cr_prison = pr;
	prison_hold(pr);
	newcr->cr_proc_dom = ns->eff_proc_dom;
	jailns_proc_dom_hold(newcr->cr_proc_dom);
	newcr->cr_ref = 1;
	newcr->cr_caps = desired_caps;

	jailns_fd_root_swap_locked(p, newfr, oldfr);
	p->p_flags |= P_JAILED;
	if (vis != NULL)
		jailns_vis_hold(vis);
	spin_lock(&p->p_spin);
	*oldcrp = p->p_ucred;
	p->p_ucred = newcr;
	*old_tdcrp = curthread->td_ucred;
	curthread->td_ucred = crhold(newcr);
	*newcrp = NULL;
	*old_visp = p->p_vis;
	p->p_vis = vis;
	spin_unlock(&p->p_spin);

	ns->flags |= JAILNS_F_SEALED;
	if (p->p_ns != ns) {
		*old_nsp = p->p_ns;
		top = jailns_common_ancestor_locked(p->p_ns, ns);
		LIST_REMOVE(p, p_nslink);
		LIST_INSERT_HEAD(&ns->procs, p, p_nslink);
		jailns_hold(ns);
		p->p_ns = ns;
		jailns_nlive_add(ns, top, notify);
		jailns_nlive_sub(*old_nsp, top, notify);
	}
	*old_execp = p->p_exec_ns;
	p->p_exec_ns = NULL;
}

int
jailns_jail_attach(struct prison *pr, struct jail_ns *ns)
{
	struct thread *td = curthread;
	struct proc *p = td->td_proc;
	struct jailns_notify notify;
	struct jailns_fd_root newfr, oldfr;
	struct nchandle root_nch;
	struct jail_ns *old_ns = NULL, *old_exec = NULL;
	struct jail_ns *become_ns = NULL, *join_ns = NULL;
	struct jailns_vis *old_vis = NULL;
	struct sysreaper *new_reap = NULL, *old_reap = NULL;
	struct ucred *newcr, *oldcr = NULL, *old_tdcr = NULL;
	char *legacy_path;
	int error;

	if ((error = caps_priv_check_td(td, SYSCAP_NOJAIL_ATTACH)) != 0 ||
	    (error = caps_priv_check_td(td, SYSCAP_NOVFS_CHROOT)) != 0)
		return (error);
	bzero(&root_nch, sizeof(root_nch));
	bzero(&newfr, sizeof(newfr));
	bzero(&oldfr, sizeof(oldfr));
	error = jailns_jail_enter_prep(pr, &root_nch, &newfr);
	if (error != 0)
		return (error);

	jailns_notify_init(&notify);
	newcr = crget();
	legacy_path = jailns_legacy_path();
retry:
	jailns_lock_exclusive();
	jailns_notify_reserve(&notify, jailns_depth(ns) +
	    2 * jailns_depth(p->p_ns));
	lwkt_gettoken(&p->p_token);
	if (ns->dead || ns->eff_prison != pr ||
	    !prison_root_matches(pr, &root_nch))
		error = EINVAL;
	else if (p->p_ns == NULL || (p->p_flags & P_WEXIT) != 0)
		error = ESRCH;
	else if (p->p_nthreads > 1 || p->p_fd->fd_refcnt > 1)
		error = EBUSY;
	else if (p->p_ucred->cr_prison != NULL ||
	    (!jailns_is_within(ns, p->p_ns) &&
	    !(jailns_legacy_allowed_locked(p) &&
	    jailns_is_child_of_path_locked(ns, legacy_path))))
		error = EPERM;
	else if (jailns_any_init_dead(p->p_ns) || jailns_any_init_dead(ns))
		error = ESHUTDOWN;
	else if (jailns_any_closed(p->p_ns) || jailns_any_closed(ns))
		error = EBUSY;
	else if ((error = jailns_seal_validate_locked(ns)) == 0 &&
	    (error = jailns_init_check_path_locked(p, ns, &become_ns,
	    &join_ns)) == 0) {
		if (become_ns != NULL && new_reap == NULL) {
			lwkt_reltoken(&p->p_token);
			jailns_unlock();
			new_reap = reaper_alloc();
			goto retry;
		}
		jailns_init_apply_locked(p, become_ns, join_ns, &new_reap,
		    &old_reap);
		jailns_jail_enter_commit_locked(p, ns, pr, &newfr, &oldfr,
		    &newcr, &oldcr, &old_tdcr, &old_vis, &old_ns, &old_exec,
		    &notify);
	}
	lwkt_reltoken(&p->p_token);
	jailns_unlock();

	kfree(legacy_path, M_JAILNS);
	reaper_free_unused(new_reap);
	if (old_reap != NULL)
		reaper_drop(old_reap);
	cache_drop(&root_nch);
	jailns_fd_root_drop(&newfr);
	jailns_fd_root_drop(&oldfr);
	if (newcr != NULL)
		crfree(newcr);
	if (oldcr != NULL)
		crfree(oldcr);
	if (old_tdcr != NULL)
		crfree(old_tdcr);
	jailns_vis_drop(old_vis);
	jailns_notify_flush(&notify);
	jailns_drop(old_ns);
	jailns_drop(old_exec);
	return (error);
}

/*
 * Find the namespace for a new jail and create it if necessary.  A process
 * in an isolation domain gets the jail below its own namespace.
 */
static int
jailns_resolve_legacy_parent(struct proc *p, struct jail_ns **parentp,
    bool *createdp)
{
	struct jail_ns *cur, *next;
	char *path;
	const char *s, *e;
	bool allowed;
	int error = 0;

	*createdp = false;
	jailns_lock_shared();
	if (p->p_ns == NULL) {
		jailns_unlock();
		return (ESRCH);
	}
	allowed = jailns_legacy_allowed_locked(p);
	cur = allowed ? &jailns_root_node : p->p_ns;
	jailns_hold(cur);
	jailns_unlock();
	if (!allowed) {
		*parentp = cur;
		return (0);
	}
	path = jailns_legacy_path();
	for (s = path; *s != '\0'; s = e) {
		size_t clen;
		int tries = 0;

		while (*s == '/')
			++s;
		if (*s == '\0')
			break;
		for (e = s; *e != '\0' && *e != '/'; ++e)
			;
		clen = (size_t)(e - s);
		for (;;) {
			jailns_lock_shared();
			if (cur->dead) {
				jailns_unlock();
				error = ENOENT;
				goto out;
			}
			next = jailns_child_find(cur, s, clen);
			if (next != NULL)
				jailns_hold(next);
			jailns_unlock();
			if (next != NULL) {
				error = 0;
				break;
			}
			error = jailns_create(cur, s, clen, 0, 0, 0755, &next);
			if (error == 0) {
				*createdp = true;
				break;
			}
			if (error != EEXIST || ++tries >= 4)
				goto out;
		}
		jailns_drop(cur);
		cur = next;
	}
out:
	kfree(path, M_JAILNS);
	if (error != 0) {
		jailns_drop(cur);
		return (error);
	}
	*parentp = cur;
	return (0);
}

int
jailns_jail_create(struct prison *pr, const char *root_path, const char *host,
    const struct sockaddr_storage *ips, u_int nips)
{
	struct proc *p = curproc;
	struct jailns_notify notify;
	struct jailns_fd_root newfr = { 0 }, oldfr = { 0 };
	struct nchandle root_nch = { 0 };
	struct jail_ns *parent = NULL, *child = NULL;
	struct jail_ns *old_ns = NULL, *old_exec = NULL;
	struct jail_ns *become_ns = NULL, *join_ns = NULL;
	struct jailns_vis *old_vis = NULL;
	struct sysreaper *new_reap = NULL, *old_reap = NULL;
	struct ucred *newcr, *oldcr = NULL, *old_tdcr = NULL;
	char jid_name[16];
	size_t jid_len, rlen;
	u_int slot, i;
	bool created_parent = false;
	int error;

	if ((error = jailns_jail_enter_prep(pr, &root_nch, &newfr)) != 0)
		return (error);
	if ((error = jailns_resolve_legacy_parent(p, &parent,
	    &created_parent)) != 0)
		goto out;

	jid_len = (size_t)ksnprintf(jid_name, sizeof(jid_name), "%d",
	    pr->pr_id);
	child = kmalloc(sizeof(*child), M_JAILNS, M_WAITOK | M_ZERO);
	RB_INIT(&child->children);
	LIST_INIT(&child->procs);
	bcopy(jid_name, child->name, jid_len + 1);
	child->refs = 1;
	for (slot = 0; slot < JAILNS_ATTR_COUNT; ++slot)
		child->attrs[slot].mode = jailns_default_modes[slot];
	child->flags = JAILNS_F_SEALED | JAILNS_F_HAS_ROOT |
	    JAILNS_F_HAS_CONF | JAILNS_F_TRANSIENT;
	rlen = strlen(root_path);
	child->local_root_path = kmalloc(rlen + 1, M_JAILNS, M_WAITOK);
	bcopy(root_path, child->local_root_path, rlen + 1);
	if (host != NULL && host[0] != '\0') {
		strlcpy(child->conf_host, host, sizeof(child->conf_host));
		child->conf_flags |= JAILNS_CONF_F_HOST;
	}
	if (nips > 0 && ips != NULL) {
		if ((size_t)nips > SIZE_MAX / sizeof(*ips)) {
			error = ENOMEM;
			goto out_child;
		}
		child->conf_ips = kmalloc(sizeof(*ips) * (size_t)nips,
		    M_JAILNS, M_WAITOK | M_NULLOK);
		if (child->conf_ips == NULL) {
			error = ENOMEM;
			goto out_child;
		}
		bcopy(ips, child->conf_ips, sizeof(*ips) * (size_t)nips);
		child->conf_nips = nips;
		for (i = 0; i < nips; ++i) {
			if (ips[i].ss_family == AF_INET)
				child->conf_flags |= JAILNS_CONF_F_IPV4;
			else if (ips[i].ss_family == AF_INET6)
				child->conf_flags |= JAILNS_CONF_F_IPV6;
		}
	}

	jailns_notify_init(&notify);
	newcr = crget();
retry:
	jailns_lock_exclusive();
	jailns_notify_reserve(&notify, jailns_depth(parent) + 1 +
	    2 * jailns_depth(p->p_ns));
	lwkt_gettoken(&p->p_token);
	if (p->p_ns == NULL || (p->p_flags & P_WEXIT) != 0)
		error = ESRCH;
	else if (p->p_nthreads > 1 || p->p_fd->fd_refcnt > 1)
		error = EBUSY;
	else if (p->p_ucred->cr_prison != NULL ||
	    (!jailns_is_within(parent, p->p_ns) &&
	    !jailns_legacy_allowed_locked(p)) || parent->eff_vis != NULL)
		error = EPERM;
	else if (parent->dead)
		error = ENOENT;
	else if (parent->eff_prison != NULL)
		error = EOPNOTSUPP;
	else if (jailns_any_init_dead(p->p_ns) || jailns_any_init_dead(parent))
		error = ESHUTDOWN;
	else if (jailns_any_closed(p->p_ns) || jailns_any_closed(parent))
		error = EBUSY;
	else if (jailns_child_find(parent, jid_name, jid_len) != NULL ||
	    jailns_ctrl_name_present_locked(parent, jid_name, jid_len))
		error = EEXIST;
	else if ((error = jailns_seal_validate_locked(parent)) == 0 &&
	    (error = jailns_init_check_path_locked(p, parent, &become_ns,
	    &join_ns)) == 0) {
		if (become_ns != NULL && new_reap == NULL) {
			lwkt_reltoken(&p->p_token);
			jailns_unlock();
			new_reap = reaper_alloc();
			goto retry;
		}
		jailns_init_apply_locked(p, become_ns, join_ns, &new_reap,
		    &old_reap);
		child->id = jailns_next_id++;
		child->parent = parent;
		jailns_hold(parent);
		child->eff_caps = parent->eff_caps;
		child->eff_iso = parent->eff_iso;
		if (parent->eff_proc_dom != NULL) {
			jailns_proc_dom_hold(parent->eff_proc_dom);
			child->eff_proc_dom = parent->eff_proc_dom;
		}
		child->eff_init_ns = parent->eff_init_ns;
		prison_hold(pr);
		child->local_prison = pr;
		child->eff_prison = pr;
		RB_INSERT(jailns_children, &parent->children, child);
		parent->flags |= JAILNS_F_SEALED;
		++parent->dirgen;
		prison_config_apply(pr, NULL, NULL, 0, 0, child, NULL);
		jailns_jail_enter_commit_locked(p, child, pr, &newfr, &oldfr,
		    &newcr, &oldcr, &old_tdcr, &old_vis, &old_ns, &old_exec,
		    &notify);
		child = NULL;
	}
	lwkt_reltoken(&p->p_token);
	jailns_unlock();

	reaper_free_unused(new_reap);
	if (old_reap != NULL)
		reaper_drop(old_reap);
	if (newcr != NULL)
		crfree(newcr);
	if (oldcr != NULL)
		crfree(oldcr);
	if (old_tdcr != NULL)
		crfree(old_tdcr);
	jailns_vis_drop(old_vis);
	jailns_notify_flush(&notify);
	jailns_drop(old_ns);
	jailns_drop(old_exec);
out_child:
	if (child != NULL) {
		if (child->local_root_path != NULL)
			kfree(child->local_root_path, M_JAILNS);
		if (child->conf_ips != NULL)
			kfree(child->conf_ips, M_JAILNS);
		kfree(child, M_JAILNS);
	}
out:
	if (created_parent || error == 0)
		jailns_run_appear_hook();
	jailns_drop(parent);
	cache_drop(&root_nch);
	jailns_fd_root_drop(&newfr);
	jailns_fd_root_drop(&oldfr);
	return (error);
}

static void
jailns_recompute_caps_locked(struct jail_ns *ns)
{
	int i;

	KKASSERT(ns->parent != NULL && (ns->flags & JAILNS_F_SEALED) == 0);
	for (i = 0; i < __SYSCAP_NUMELMS; ++i)
		ns->eff_caps.caps[i] = ns->parent->eff_caps.caps[i] |
		    ns->local_caps.caps[i];
}

int
jailns_proc_migrate(struct jail_ns *ns, pid_t pid, struct ucred *cred,
    pid_t caller_pid, uint64_t caller_forkid, struct jail_ns *writer_ns)
{
	struct jailns_notify notify;
	struct jail_ns *closer_ns, *old;
	struct ucred *pcred;
	struct proc *p;
	bool by_zero;
	int error;

	if (curproc == NULL)
		return (EPERM);
	by_zero = (pid == 0);
	if (by_zero) {
		if (caller_pid < 0)
			return (EPERM);
		pid = caller_pid;
	}
	if (pid <= 0)
		return (EINVAL);
	if (pid == curproc->p_pid) {
		p = curproc;
		PHOLD(p);
	} else {
		p = pfind(pid);
		if (p == NULL)
			return (ESRCH);
	}
	if (by_zero && p->p_forkid != caller_forkid) {
		PRELE(p);
		return (ESRCH);
	}
	if (p->p_flags & P_SYSTEM) {
		PRELE(p);
		return (EINVAL);
	}

	jailns_notify_init(&notify);
	old = NULL;
	pcred = NULL;
	jailns_lock_exclusive();
	closer_ns = curproc->p_ns;
	if (ns->dead) {
		error = ENOENT;
	} else if (!jailns_attr_can_write(&ns->attrs[JAILNS_ATTR_PIDS], cred)) {
		error = EACCES;
	} else if (!jailns_is_within(ns, writer_ns) ||
	    !jailns_is_within(ns, closer_ns)) {
		error = EPERM;
	} else {
		jailns_notify_reserve(&notify, jailns_depth(ns));
		lwkt_gettoken(&p->p_token);
		if (p->p_flags & P_WEXIT) {
			error = ESRCH;
		} else if (p->p_stat == SIDL || p->p_ns == NULL) {
			error = EBUSY;
		} else {
			spin_lock(&p->p_spin);
			pcred = crhold(p->p_ucred);
			spin_unlock(&p->p_spin);
			error = p_trespass(cred, pcred);
			if (error == 0 && p->p_ns != ns) {
				if (jailns_any_init_dead(p->p_ns) ||
				    jailns_any_init_dead(ns)) {
					error = ESHUTDOWN;
				} else if (jailns_any_closed(p->p_ns) ||
				    jailns_any_closed(ns)) {
					error = EBUSY;
				} else if (!jailns_is_within(p->p_ns,
				    writer_ns) ||
				    !jailns_is_within(p->p_ns, closer_ns) ||
				    !jailns_is_within(ns, p->p_ns) ||
				    !jailns_env_equal_locked(p->p_ns, ns) ||
				    !jailns_attr_can_write(
				    &p->p_ns->attrs[JAILNS_ATTR_PIDS], cred)) {
					error = EPERM;
				} else {
					error = jailns_seal_validate_locked(ns);
				}
			}
			if (error == 0 && p->p_ns != ns) {
				old = p->p_ns;
				ns->flags |= JAILNS_F_SEALED;
				LIST_REMOVE(p, p_nslink);
				LIST_INSERT_HEAD(&ns->procs, p, p_nslink);
				jailns_hold(ns);
				p->p_ns = ns;
				jailns_nlive_add(ns, old, &notify);
			}
		}
		lwkt_reltoken(&p->p_token);
	}
	jailns_unlock();

	if (pcred != NULL)
		crfree(pcred);
	jailns_notify_flush(&notify);
	if (old != NULL)
		jailns_drop(old);
	PRELE(p);
	return (error);
}

void
jailns_procs_snapshot(struct jail_ns *ns, pid_t **pidsp, u_int *countp)
{
	struct proc *p;
	pid_t *pids;
	u_int capacity, count;

	capacity = 16;
	for (;;) {
		pids = kmalloc(sizeof(*pids) * capacity, M_JAILNS, M_WAITOK);
		count = 0;
		jailns_lock_shared();
		LIST_FOREACH(p, &ns->procs, p_nslink) {
			if (p->p_stat == SIDL)
				continue;
			if (count < capacity)
				pids[count] = p->p_pid;
			++count;
		}
		jailns_unlock();
		if (count <= capacity)
			break;
		kfree(pids, M_JAILNS);
		capacity = count + 16;
	}
	*pidsp = pids;
	*countp = count;
}

void
jailns_procs_free(pid_t *pids)
{
	kfree(pids, M_JAILNS);
}

/* Preorder successor of cur within the subtree rooted at top, or NULL. */
static struct jail_ns *
jailns_subtree_next(struct jail_ns *top, struct jail_ns *cur)
{
	struct jail_ns *next;

	if ((next = RB_MIN(jailns_children, &cur->children)) != NULL)
		return (next);
	while (cur != top) {
		next = RB_NEXT(jailns_children, &cur->parent->children, cur);
		if (next != NULL)
			return (next);
		cur = cur->parent;
	}
	return (NULL);
}

int
jailns_kill(struct jail_ns *ns)
{
	struct jail_ns *cur;
	struct proc **targets;
	struct proc *p;
	u_int capacity, count, index;
	int error;

	if (ns == &jailns_root_node)
		return (EINVAL);

	capacity = 32;
	targets = NULL;
	count = 0;
	error = 0;
	for (;;) {
		targets = kmalloc(sizeof(*targets) * capacity, M_JAILNS,
		    M_WAITOK);
		jailns_lock_exclusive();
		if (ns->dead) {
			jailns_unlock();
			kfree(targets, M_JAILNS);
			return (ENOENT);
		}
		if (ns->nlive == 0) {
			jailns_unlock();
			kfree(targets, M_JAILNS);
			return (0);
		}
		if (ns->nlive > capacity) {
			capacity = ns->nlive + 16;
			jailns_unlock();
			kfree(targets, M_JAILNS);
			continue;
		}
		ns->closed = 1;
		count = 0;
		for (cur = ns; cur != NULL; cur = jailns_subtree_next(ns, cur)) {
			LIST_FOREACH(p, &cur->procs, p_nslink) {
				if (p->p_flags & P_SYSTEM)
					continue;
				KKASSERT(count < capacity);
				PHOLD(p);
				targets[count++] = p;
			}
		}
		jailns_unlock();
		break;
	}

	for (index = 0; index < count; ++index) {
		ksignal(targets[index], SIGKILL);
		PRELE(targets[index]);
	}
	kfree(targets, M_JAILNS);
	return (error);
}

bool
jailns_conf_present(const struct jail_ns *ns)
{
	return ((ns->flags & JAILNS_F_HAS_CONF) != 0);
}

static void
jailns_static_attr_init_locked(struct jail_ns *ns, u_int slot)
{
	ns->attrs[slot].uid = ns->attrs[JAILNS_ATTR_DIR].uid;
	ns->attrs[slot].gid = ns->attrs[JAILNS_ATTR_DIR].gid;
	ns->attrs[slot].mode = jailns_default_modes[slot];
}

static void
jailns_exec_sync_locked(struct jail_ns *ns, bool was_exec)
{
	bool now_exec = jailns_exec_present(ns);

	if (!was_exec && now_exec) {
		jailns_static_attr_init_locked(ns, JAILNS_ATTR_EXEC);
		++ns->dirgen;
	} else if (was_exec && !now_exec) {
		++ns->dirgen;
	}
}

int
jailns_conf_create(struct jail_ns *ns, struct ucred *cred)
{
	int error;

	if (ns == &jailns_root_node)
		return (EOPNOTSUPP);
	jailns_lock_exclusive();
	if (ns->dead) {
		error = ENOENT;
	} else if ((ns->flags & JAILNS_F_SEALED) != 0) {
		error = EROFS;
	} else if (!jailns_attr_can_write(&ns->attrs[JAILNS_ATTR_DIR], cred)) {
		error = EACCES;
	} else {
		if ((ns->flags & JAILNS_F_HAS_CONF) == 0) {
			jailns_static_attr_init_locked(ns, JAILNS_ATTR_CONF);
			ns->flags = (ns->flags | JAILNS_F_HAS_CONF) &
			    ~JAILNS_F_TRANSIENT;
			++ns->ctrl_gen[JAILNS_ATTR_CONF];
		}
		error = 0;
	}
	jailns_unlock();
	return (error);
}

int
jailns_conf_remove(struct jail_ns *ns, struct ucred *cred)
{
	struct sockaddr_storage *old_ips = NULL;
	struct iplist empty_ips, old_pr_ips;
	int error;

	SLIST_INIT(&empty_ips);
	SLIST_INIT(&old_pr_ips);
	jailns_lock_exclusive();
	if (ns->dead || (ns->flags & JAILNS_F_HAS_CONF) == 0) {
		error = ENOENT;
	} else if ((ns->flags & JAILNS_F_SEALED) != 0) {
		error = EROFS;
	} else if (!jailns_attr_can_write(&ns->attrs[JAILNS_ATTR_DIR], cred)) {
		error = EACCES;
	} else {
		ns->flags &= ~(JAILNS_F_HAS_CONF | JAILNS_F_TRANSIENT);
		ns->conf_flags = 0;
		ns->eff_init_ns = ns->parent->eff_init_ns;
		ns->conf_caps_mask = 0;
		ns->conf_caps_val = 0;
		ns->conf_host[0] = '\0';
		old_ips = ns->conf_ips;
		ns->conf_ips = NULL;
		ns->conf_nips = 0;
		if (ns->local_prison != NULL)
			jailns_sync_prison_conf_locked(ns, &empty_ips, NULL,
			    &old_pr_ips);
		++ns->ctrl_gen[JAILNS_ATTR_CONF];
		error = 0;
	}
	jailns_unlock();
	if (old_ips != NULL)
		kfree(old_ips, M_JAILNS);
	prison_ip_list_free(&old_pr_ips);
	return (error);
}

void
jailns_conf_free(struct jailns_conf *confp)
{
	if (confp->ips != NULL) {
		kfree(confp->ips, M_JAILNS);
		confp->ips = NULL;
	}
	confp->nips = 0;
}

int
jailns_conf_get(struct jail_ns *ns, struct jailns_conf *confp)
{
	struct sockaddr_storage *ips = NULL;
	u_int cap = 0, need;
	int error;

	bzero(confp, sizeof(*confp));
	for (;;) {
		jailns_lock_shared();
		if (ns->dead || (ns->flags & JAILNS_F_HAS_CONF) == 0) {
			error = ENOENT;
			jailns_unlock();
			break;
		}
		need = ns->conf_nips;
		if (need > cap) {
			jailns_unlock();
			if (ips != NULL)
				kfree(ips, M_JAILNS);
			cap = need;
			ips = kmalloc(sizeof(*ips) * cap, M_JAILNS, M_WAITOK);
			continue;
		}
		confp->flags = ns->conf_flags |
		    ((ns->flags & JAILNS_F_TRANSIENT) ?
		    JAILNS_CONF_F_TRANSIENT : 0);
		confp->caps_mask = ns->conf_caps_mask;
		confp->caps_val = ns->conf_caps_val;
		strlcpy(confp->host, ns->conf_host, sizeof(confp->host));
		confp->nips = need;
		if (need > 0)
			bcopy(ns->conf_ips, ips, sizeof(*ips) * need);
		jailns_unlock();
		error = 0;
		break;
	}
	if (error == 0 && confp->nips > 0)
		confp->ips = ips;
	else if (ips != NULL)
		kfree(ips, M_JAILNS);
	return (error);
}

int
jailns_conf_set(struct jail_ns *ns, const struct jailns_conf *conf,
    uint64_t expected_gen, struct ucred *cred)
{
	struct sockaddr_storage *new_ips = NULL, *old_ips = NULL;
	struct iplist new_pr_ips, old_pr_ips;
	int error;

	if (conf->nips > JAILNS_CONF_MAX_IPS ||
	    (conf->nips > 0 && conf->ips == NULL) ||
	    ((conf->flags & JAILNS_CONF_F_HOST) != 0 && conf->host[0] == '\0'))
		return (EINVAL);
	if (conf->nips > 0) {
		new_ips = kmalloc(sizeof(*new_ips) * conf->nips, M_JAILNS,
		    M_WAITOK);
		bcopy(conf->ips, new_ips, sizeof(*new_ips) * conf->nips);
	}
	jailns_build_prison_ips(conf->ips, conf->nips, &new_pr_ips);
	SLIST_INIT(&old_pr_ips);

	jailns_lock_exclusive();
	if (ns->dead || (ns->flags & JAILNS_F_HAS_CONF) == 0) {
		error = ENOENT;
	} else if ((ns->flags & JAILNS_F_SEALED) != 0) {
		error = EROFS;
	} else if (!jailns_attr_can_write(&ns->attrs[JAILNS_ATTR_CONF], cred)) {
		error = EACCES;
	} else if (expected_gen != 0 &&
	    ns->ctrl_gen[JAILNS_ATTR_CONF] != expected_gen) {
		error = EAGAIN;
	} else {
		ns->flags = (conf->flags & JAILNS_CONF_F_TRANSIENT) ?
		    (ns->flags | JAILNS_F_TRANSIENT) :
		    (ns->flags & ~JAILNS_F_TRANSIENT);
		ns->conf_flags = conf->flags & ~JAILNS_CONF_F_TRANSIENT;
		ns->eff_init_ns = (ns->conf_flags & JAILNS_CONF_F_INIT) != 0 ?
		    ns : ns->parent->eff_init_ns;
		ns->conf_caps_mask = conf->caps_mask;
		ns->conf_caps_val = conf->caps_val & conf->caps_mask;
		strlcpy(ns->conf_host, (conf->flags & JAILNS_CONF_F_HOST) ?
		    conf->host : "", sizeof(ns->conf_host));
		old_ips = ns->conf_ips;
		ns->conf_ips = new_ips;
		ns->conf_nips = conf->nips;
		new_ips = NULL;
		if (ns->local_prison != NULL)
			jailns_sync_prison_conf_locked(ns, &new_pr_ips, NULL,
			    &old_pr_ips);
		++ns->ctrl_gen[JAILNS_ATTR_CONF];
		error = 0;
	}
	jailns_unlock();

	if (new_ips != NULL)
		kfree(new_ips, M_JAILNS);
	if (old_ips != NULL)
		kfree(old_ips, M_JAILNS);
	prison_ip_list_free(&new_pr_ips);
	prison_ip_list_free(&old_pr_ips);
	return (error);
}

bool
jailns_root_present(const struct jail_ns *ns)
{
	return ((ns->flags & JAILNS_F_HAS_ROOT) != 0);
}

int
jailns_root_create(struct jail_ns *ns, struct ucred *cred)
{
	int error;

	if (ns == &jailns_root_node)
		return (EOPNOTSUPP);
	if ((error = caps_priv_check(cred, SYSCAP_NOJAIL_CREATE)) != 0 ||
	    (error = caps_priv_check(cred, SYSCAP_NOVFS_CHROOT)) != 0)
		return (error);
	jailns_lock_exclusive();
	if (ns->dead) {
		error = ENOENT;
	} else if ((ns->flags & JAILNS_F_SEALED) != 0) {
		error = EROFS;
	} else if (!jailns_attr_can_write(&ns->attrs[JAILNS_ATTR_DIR], cred)) {
		error = EACCES;
	} else if (ns->parent->eff_prison != NULL) {
		error = EOPNOTSUPP;
	} else if (ns->parent->eff_vis != NULL) {
		error = EPERM;
	} else {
		if ((ns->flags & JAILNS_F_HAS_ROOT) == 0) {
			jailns_static_attr_init_locked(ns, JAILNS_ATTR_ROOT);
			jailns_static_attr_init_locked(ns, JAILNS_ATTR_ID);
			ns->flags |= JAILNS_F_HAS_ROOT;
			++ns->ctrl_gen[JAILNS_ATTR_ROOT];
		}
		error = 0;
	}
	jailns_unlock();
	return (error);
}

static void
jailns_root_clear_locked(struct jail_ns *ns, bool remove_ctrl,
    struct prison **old_prp, char **old_pathp)
{
	bool was_exec = jailns_exec_present(ns);

	*old_prp = jailns_detach_prison_locked(ns);
	*old_pathp = ns->local_root_path;
	ns->local_root_path = NULL;
	if (remove_ctrl)
		ns->flags &= ~JAILNS_F_HAS_ROOT;
	jailns_exec_sync_locked(ns, was_exec);
	if (*old_prp != NULL)
		++ns->dirgen;
	++ns->ctrl_gen[JAILNS_ATTR_ROOT];
}

int
jailns_root_remove(struct jail_ns *ns, struct ucred *cred)
{
	struct prison *old_pr = NULL;
	char *old_path = NULL;
	int error;

	jailns_lock_exclusive();
	if (ns->dead || (ns->flags & JAILNS_F_HAS_ROOT) == 0) {
		error = ENOENT;
	} else if ((ns->flags & JAILNS_F_SEALED) != 0) {
		error = EROFS;
	} else if (!jailns_attr_can_write(&ns->attrs[JAILNS_ATTR_DIR], cred)) {
		error = EACCES;
	} else {
		jailns_root_clear_locked(ns, true, &old_pr, &old_path);
		error = 0;
	}
	jailns_unlock();
	if (old_pr != NULL)
		prison_free(old_pr);
	if (old_path != NULL)
		kfree(old_path, M_JAILNS);
	return (error);
}

int
jailns_root_get(struct jail_ns *ns, char *buf, size_t bufsz)
{
	int error;

	jailns_lock_shared();
	if (ns->dead || (ns->flags & JAILNS_F_HAS_ROOT) == 0) {
		error = ENOENT;
	} else {
		strlcpy(buf, ns->local_root_path != NULL ?
		    ns->local_root_path : "", bufsz);
		error = 0;
	}
	jailns_unlock();
	return (error);
}

static int
jailns_root_resolve(const char *path, size_t pathlen, struct ucred *cred,
    struct nchandle *nchp, char **canonp)
{
	struct nlookupdata nd;
	struct vnode *vp;
	char *tmp, *fullpath, *freepath;
	size_t clen, i;
	int error;

	if (pathlen == 0 || pathlen >= MAXPATHLEN || path[0] != '/')
		return (EINVAL);
	for (i = 0; i < pathlen; ++i) {
		if (path[i] == '\0')
			return (EINVAL);
	}
	tmp = kmalloc(pathlen + 1, M_JAILNS, M_WAITOK);
	bcopy(path, tmp, pathlen);
	tmp[pathlen] = '\0';
	error = nlookup_init(&nd, tmp, UIO_SYSSPACE, NLC_FOLLOW);
	if (error == 0) {
		nd.nl_cred = cred;
		error = nlookup(&nd);
	}
	if (error == 0)
		cache_copy(&nd.nl_nch, nchp);
	nlookup_done(&nd);
	if (error != 0) {
		kfree(tmp, M_JAILNS);
		return (error);
	}
	error = kern_chroot_getvp(nchp, cred, &vp);
	if (error != 0) {
		cache_drop(nchp);
		kfree(tmp, M_JAILNS);
		return (error);
	}
	vrele(vp);
	if (curproc != NULL &&
	    cache_fullpath_refd(curproc, nchp, NULL, &fullpath, &freepath,
	    0) == 0) {
		clen = strlen(fullpath);
		*canonp = kmalloc(clen + 1, M_JAILNS, M_WAITOK);
		bcopy(fullpath, *canonp, clen + 1);
		kfree(freepath, M_TEMP);
		kfree(tmp, M_JAILNS);
	} else {
		*canonp = tmp;
	}
	return (0);
}

int
jailns_root_set(struct jail_ns *ns, const char *path, size_t pathlen,
    uint64_t expected_gen, struct ucred *cred)
{
	struct nchandle root_nch, swap_nch, old_root;
	struct prison *new_pr = NULL, *old_pr = NULL;
	struct iplist new_pr_ips, old_pr_ips;
	struct jailns_conf conf;
	char *canon = NULL, *old_path = NULL;
	uint64_t conf_gen;
	int error;

	if ((error = caps_priv_check(cred, SYSCAP_NOJAIL_CREATE)) != 0 ||
	    (error = caps_priv_check(cred, SYSCAP_NOVFS_CHROOT)) != 0)
		return (error);
	if (pathlen == 0) {
		jailns_lock_exclusive();
		if (ns->dead || (ns->flags & JAILNS_F_HAS_ROOT) == 0)
			error = ENOENT;
		else if ((ns->flags & JAILNS_F_SEALED) != 0)
			error = EROFS;
		else if (!jailns_attr_can_write(&ns->attrs[JAILNS_ATTR_ROOT],
		    cred))
			error = EACCES;
		else if (expected_gen != 0 &&
		    ns->ctrl_gen[JAILNS_ATTR_ROOT] != expected_gen)
			error = EAGAIN;
		else {
			jailns_root_clear_locked(ns, false, &old_pr, &old_path);
			error = 0;
		}
		jailns_unlock();
		if (old_pr != NULL)
			prison_free(old_pr);
		if (old_path != NULL)
			kfree(old_path, M_JAILNS);
		return (error);
	}
	if (jailns_vis_active(curthread))
		return (EPERM);
	bzero(&root_nch, sizeof(root_nch));
	bzero(&swap_nch, sizeof(swap_nch));
	bzero(&old_root, sizeof(old_root));
	SLIST_INIT(&new_pr_ips);
	SLIST_INIT(&old_pr_ips);
	error = jailns_root_resolve(path, pathlen, cred, &root_nch, &canon);
	if (error != 0)
		return (error);
	cache_copy(&root_nch, &swap_nch);

	for (;;) {
		bool need_pr;

		jailns_lock_shared();
		need_pr = !ns->dead && (ns->flags & JAILNS_F_SEALED) == 0 &&
		    ns->local_prison == NULL;
		conf_gen = ns->ctrl_gen[JAILNS_ATTR_CONF];
		jailns_unlock();

		if (need_pr && new_pr == NULL) {
			error = prison_alloc_unpublished(&root_nch, &new_pr);
			if (error != 0)
				break;
		}
		prison_ip_list_free(&new_pr_ips);
		if (need_pr && jailns_conf_get(ns, &conf) == 0) {
			jailns_build_prison_ips(conf.ips, conf.nips,
			    &new_pr_ips);
			jailns_conf_free(&conf);
		}
		jailns_lock_exclusive();
		if (ns->dead || (ns->flags & JAILNS_F_HAS_ROOT) == 0) {
			error = ENOENT;
		} else if ((ns->flags & JAILNS_F_SEALED) != 0) {
			error = EROFS;
		} else if (!jailns_attr_can_write(&ns->attrs[JAILNS_ATTR_ROOT],
		    cred)) {
			error = EACCES;
		} else if (expected_gen != 0 &&
		    ns->ctrl_gen[JAILNS_ATTR_ROOT] != expected_gen) {
			error = EAGAIN;
		} else if (ns->parent->eff_prison != NULL) {
			error = EOPNOTSUPP;
		} else if (ns->parent->eff_vis != NULL) {
			error = EPERM;
		} else if (ns->local_prison == NULL &&
		    (new_pr == NULL ||
		    ns->ctrl_gen[JAILNS_ATTR_CONF] != conf_gen)) {
			jailns_unlock();
			continue;
		} else {
			if (ns->local_prison == NULL) {
				bool was_exec = jailns_exec_present(ns);

				ns->local_prison = new_pr;
				ns->eff_prison = new_pr;
				new_pr = NULL;
				jailns_sync_prison_conf_locked(ns, &new_pr_ips,
				    ns, &old_pr_ips);
				jailns_static_attr_init_locked(ns,
				    JAILNS_ATTR_ID);
				jailns_exec_sync_locked(ns, was_exec);
				++ns->dirgen;
			} else {
				prison_swap_root(ns->local_prison, &swap_nch,
				    &old_root);
				bzero(&swap_nch, sizeof(swap_nch));
			}
			old_path = ns->local_root_path;
			ns->local_root_path = canon;
			canon = NULL;
			++ns->ctrl_gen[JAILNS_ATTR_ROOT];
			error = 0;
		}
		jailns_unlock();
		break;
	}
	cache_drop(&root_nch);
	if (swap_nch.ncp != NULL)
		cache_drop(&swap_nch);
	if (old_root.ncp != NULL)
		cache_drop(&old_root);
	if (new_pr != NULL)
		prison_free(new_pr);
	prison_ip_list_free(&new_pr_ips);
	prison_ip_list_free(&old_pr_ips);
	if (canon != NULL)
		kfree(canon, M_JAILNS);
	if (old_path != NULL)
		kfree(old_path, M_JAILNS);
	return (error);
}

bool
jailns_id_present(const struct jail_ns *ns)
{
	return (ns->eff_prison != NULL);
}

int
jailns_id_get(struct jail_ns *ns, int *jidp)
{
	int error;

	jailns_lock_shared();
	if (ns->dead || ns->eff_prison == NULL) {
		error = ENOENT;
	} else {
		*jidp = ns->eff_prison->pr_id;
		error = 0;
	}
	jailns_unlock();
	return (error);
}

bool
jailns_iso_present(const struct jail_ns *ns)
{
	return ((ns->flags & JAILNS_F_HAS_ISO) != 0);
}

int
jailns_iso_create(struct jail_ns *ns, struct ucred *cred)
{
	int error;

	if (ns == &jailns_root_node)
		return (EOPNOTSUPP);
	jailns_lock_exclusive();
	if (ns->dead) {
		error = ENOENT;
	} else if ((ns->flags & JAILNS_F_SEALED) != 0) {
		error = EROFS;
	} else if (!jailns_attr_can_write(&ns->attrs[JAILNS_ATTR_DIR], cred)) {
		error = EACCES;
	} else {
		if ((ns->flags & JAILNS_F_HAS_ISO) == 0) {
			jailns_static_attr_init_locked(ns,
			    JAILNS_ATTR_ISOLATION);
			ns->flags |= JAILNS_F_HAS_ISO;
			++ns->ctrl_gen[JAILNS_ATTR_ISOLATION];
		}
		error = 0;
	}
	jailns_unlock();
	return (error);
}

int
jailns_iso_remove(struct jail_ns *ns, struct ucred *cred)
{
	struct jailns_proc_dom *old_local = NULL, *old_eff = NULL;
	bool was_exec;
	int error;

	jailns_lock_exclusive();
	if (ns->dead || (ns->flags & JAILNS_F_HAS_ISO) == 0) {
		error = ENOENT;
	} else if ((ns->flags & JAILNS_F_SEALED) != 0) {
		error = EROFS;
	} else if (!jailns_attr_can_write(&ns->attrs[JAILNS_ATTR_DIR], cred)) {
		error = EACCES;
	} else {
		was_exec = jailns_exec_present(ns);
		ns->flags &= ~JAILNS_F_HAS_ISO;
		ns->local_iso = 0;
		ns->eff_iso = ns->parent->eff_iso;
		old_local = ns->local_proc_dom;
		old_eff = ns->eff_proc_dom;
		ns->local_proc_dom = NULL;
		ns->eff_proc_dom = ns->parent->eff_proc_dom;
		jailns_proc_dom_hold(ns->eff_proc_dom);
		jailns_exec_sync_locked(ns, was_exec);
		++ns->ctrl_gen[JAILNS_ATTR_ISOLATION];
		error = 0;
	}
	jailns_unlock();
	jailns_proc_dom_drop(old_local);
	jailns_proc_dom_drop(old_eff);
	return (error);
}

int
jailns_iso_get(struct jail_ns *ns, uint32_t *flagsp)
{
	int error;

	jailns_lock_shared();
	if (ns->dead || (ns->flags & JAILNS_F_HAS_ISO) == 0) {
		error = ENOENT;
	} else {
		*flagsp = ns->local_iso;
		error = 0;
	}
	jailns_unlock();
	return (error);
}

int
jailns_iso_set(struct jail_ns *ns, uint32_t flags, uint64_t expected_gen,
    struct ucred *cred)
{
	struct jailns_proc_dom *new_dom = NULL;
	struct jailns_proc_dom *old_local = NULL, *old_eff = NULL;
	bool was_exec;
	int error;

	if ((flags & ~JAILNS_ISO_VALID) != 0)
		return (EINVAL);
	if ((flags & JAILNS_ISO_PROC) != 0)
		new_dom = kmalloc(sizeof(*new_dom), M_JAILNS,
		    M_WAITOK | M_ZERO);

	jailns_lock_exclusive();
	if (ns->dead || (ns->flags & JAILNS_F_HAS_ISO) == 0) {
		error = ENOENT;
	} else if ((ns->flags & JAILNS_F_SEALED) != 0) {
		error = EROFS;
	} else if (!jailns_attr_can_write(&ns->attrs[JAILNS_ATTR_ISOLATION],
	    cred)) {
		error = EACCES;
	} else if (expected_gen != 0 &&
	    ns->ctrl_gen[JAILNS_ATTR_ISOLATION] != expected_gen) {
		error = EAGAIN;
	} else if ((flags & JAILNS_ISO_PROC) != 0 &&
	    ns->local_proc_dom == NULL && ns->parent->eff_proc_dom != NULL &&
	    ns->parent->eff_proc_dom->depth >= JAILNS_PROC_DOM_MAX_DEPTH) {
		error = ELOOP;
	} else {
		was_exec = jailns_exec_present(ns);
		if ((flags & JAILNS_ISO_PROC) != 0) {
			if (ns->local_proc_dom == NULL) {
				struct jailns_proc_dom *pdom =
				    ns->parent->eff_proc_dom;

				new_dom->parent = pdom;
				jailns_proc_dom_hold(pdom);
				new_dom->depth = pdom != NULL ?
				    pdom->depth + 1 : 1;
				new_dom->id = jailns_next_proc_dom_id++;
				new_dom->refs = 2; /* local + eff */
				old_eff = ns->eff_proc_dom;
				ns->local_proc_dom = new_dom;
				ns->eff_proc_dom = new_dom;
				new_dom = NULL;
			}
		} else if (ns->local_proc_dom != NULL) {
			old_local = ns->local_proc_dom;
			old_eff = ns->eff_proc_dom;
			ns->local_proc_dom = NULL;
			ns->eff_proc_dom = ns->parent->eff_proc_dom;
			jailns_proc_dom_hold(ns->eff_proc_dom);
		}
		ns->local_iso = flags;
		ns->eff_iso = ns->parent->eff_iso | flags;
		jailns_exec_sync_locked(ns, was_exec);
		++ns->ctrl_gen[JAILNS_ATTR_ISOLATION];
		error = 0;
	}
	jailns_unlock();

	if (new_dom != NULL)
		kfree(new_dom, M_JAILNS);
	jailns_proc_dom_drop(old_local);
	jailns_proc_dom_drop(old_eff);
	return (error);
}

bool
jailns_cap_present(const struct jail_ns *ns)
{
	return ((ns->flags & JAILNS_F_HAS_CAPS) != 0);
}

int
jailns_cap_create(struct jail_ns *ns, struct ucred *cred)
{
	int error;

	if (ns == &jailns_root_node)
		return (EOPNOTSUPP);
	jailns_lock_exclusive();
	if (ns->dead) {
		error = ENOENT;
	} else if ((ns->flags & JAILNS_F_SEALED) != 0) {
		error = EROFS;
	} else if (!jailns_attr_can_write(&ns->attrs[JAILNS_ATTR_DIR], cred)) {
		error = EACCES;
	} else {
		if ((ns->flags & JAILNS_F_HAS_CAPS) == 0) {
			jailns_static_attr_init_locked(ns,
			    JAILNS_ATTR_CAPABILITY);
			ns->flags |= JAILNS_F_HAS_CAPS;
			bzero(&ns->local_caps, sizeof(ns->local_caps));
			jailns_recompute_caps_locked(ns);
			++ns->ctrl_gen[JAILNS_ATTR_CAPABILITY];
		}
		error = 0;
	}
	jailns_unlock();
	return (error);
}

int
jailns_cap_remove(struct jail_ns *ns, struct ucred *cred)
{
	int error;

	jailns_lock_exclusive();
	if (ns->dead || (ns->flags & JAILNS_F_HAS_CAPS) == 0) {
		error = ENOENT;
	} else if ((ns->flags & JAILNS_F_SEALED) != 0) {
		error = EROFS;
	} else if (!jailns_attr_can_write(&ns->attrs[JAILNS_ATTR_DIR], cred)) {
		error = EACCES;
	} else {
		bool was_exec = jailns_exec_present(ns);

		ns->flags &= ~JAILNS_F_HAS_CAPS;
		bzero(&ns->local_caps, sizeof(ns->local_caps));
		jailns_recompute_caps_locked(ns);
		jailns_exec_sync_locked(ns, was_exec);
		++ns->ctrl_gen[JAILNS_ATTR_CAPABILITY];
		error = 0;
	}
	jailns_unlock();
	return (error);
}

int
jailns_cap_get(struct jail_ns *ns, struct syscaps *capsp)
{
	int error;

	jailns_lock_shared();
	if (ns->dead || (ns->flags & JAILNS_F_HAS_CAPS) == 0) {
		error = ENOENT;
	} else {
		*capsp = ns->local_caps;
		error = 0;
	}
	jailns_unlock();
	return (error);
}

int
jailns_cap_set(struct jail_ns *ns, const struct syscaps *caps,
    uint64_t expected_gen, struct ucred *cred)
{
	int error;

	jailns_lock_exclusive();
	if (ns->dead || (ns->flags & JAILNS_F_HAS_CAPS) == 0) {
		error = ENOENT;
	} else if ((ns->flags & JAILNS_F_SEALED) != 0) {
		error = EROFS;
	} else if (!jailns_attr_can_write(&ns->attrs[JAILNS_ATTR_CAPABILITY],
	    cred)) {
		error = EACCES;
	} else if (expected_gen != 0 &&
	    ns->ctrl_gen[JAILNS_ATTR_CAPABILITY] != expected_gen) {
		error = EAGAIN;
	} else {
		bool was_exec = jailns_exec_present(ns);

		ns->local_caps = *caps;
		jailns_recompute_caps_locked(ns);
		jailns_exec_sync_locked(ns, was_exec);
		++ns->ctrl_gen[JAILNS_ATTR_CAPABILITY];
		error = 0;
	}
	jailns_unlock();
	return (error);
}

static struct jailns_vis *
jailns_vis_alloc(const struct jailns_vis_spec *specs, u_int count)
{
	struct jailns_vis *vis;
	size_t strbytes = 0, total;
	char *dst;
	u_int i;

	for (i = 0; i < count; ++i)
		strbytes += (size_t)specs[i].pathlen + 1;
	total = sizeof(*vis) + sizeof(vis->rules[0]) * count + strbytes;
	vis = kmalloc(total, M_JAILNS, M_WAITOK | M_ZERO);
	vis->refs = 1;
	vis->nrules = count;
	dst = (char *)&vis->rules[count];
	for (i = 0; i < count; ++i) {
		bcopy(specs[i].path, dst, specs[i].pathlen);
		dst[specs[i].pathlen] = '\0';
		vis->rules[i].path = dst;
		vis->rules[i].pathlen = specs[i].pathlen;
		vis->rules[i].perms = specs[i].perms;
		dst += (size_t)specs[i].pathlen + 1;
	}
	return (vis);
}

bool
jailns_vis_present(const struct jail_ns *ns)
{
	return ((ns->flags & JAILNS_F_HAS_VIS) != 0);
}

int
jailns_vis_create(struct jail_ns *ns, struct ucred *cred)
{
	struct jailns_vis *vis, *old_eff = NULL;
	int error;

	if (ns == &jailns_root_node)
		return (EOPNOTSUPP);
	vis = jailns_vis_alloc(NULL, 0);
	jailns_lock_exclusive();
	if (ns->dead) {
		error = ENOENT;
	} else if ((ns->flags & JAILNS_F_SEALED) != 0) {
		error = EROFS;
	} else if (!jailns_attr_can_write(&ns->attrs[JAILNS_ATTR_DIR], cred)) {
		error = EACCES;
	} else if ((ns->flags & JAILNS_F_HAS_VIS) != 0) {
		error = 0;
	} else {
		bool was_exec = jailns_exec_present(ns);

		jailns_static_attr_init_locked(ns, JAILNS_ATTR_VISIBILITY);
		if (ns->parent->eff_vis != NULL) {
			jailns_vis_hold(ns->parent->eff_vis);
			vis->parent = ns->parent->eff_vis;
		}
		old_eff = ns->eff_vis;
		ns->flags |= JAILNS_F_HAS_VIS;
		ns->local_vis = vis;
		jailns_vis_hold(vis);
		ns->eff_vis = vis;
		jailns_exec_sync_locked(ns, was_exec);
		++ns->ctrl_gen[JAILNS_ATTR_VISIBILITY];
		vis = NULL;
		error = 0;
	}
	jailns_unlock();
	if (vis != NULL)
		jailns_vis_drop(vis);
	if (old_eff != NULL)
		jailns_vis_drop(old_eff);
	return (error);
}

int
jailns_vis_remove(struct jail_ns *ns, struct ucred *cred)
{
	struct jailns_vis *old_local = NULL, *old_eff = NULL;
	int error;

	jailns_lock_exclusive();
	if (ns->dead || (ns->flags & JAILNS_F_HAS_VIS) == 0) {
		error = ENOENT;
	} else if ((ns->flags & JAILNS_F_SEALED) != 0) {
		error = EROFS;
	} else if (!jailns_attr_can_write(&ns->attrs[JAILNS_ATTR_DIR], cred)) {
		error = EACCES;
	} else {
		bool was_exec = jailns_exec_present(ns);

		old_local = ns->local_vis;
		old_eff = ns->eff_vis;
		ns->flags &= ~JAILNS_F_HAS_VIS;
		ns->local_vis = NULL;
		ns->eff_vis = ns->parent->eff_vis;
		if (ns->eff_vis != NULL)
			jailns_vis_hold(ns->eff_vis);
		jailns_exec_sync_locked(ns, was_exec);
		++ns->ctrl_gen[JAILNS_ATTR_VISIBILITY];
		error = 0;
	}
	jailns_unlock();
	if (old_local != NULL)
		jailns_vis_drop(old_local);
	if (old_eff != NULL)
		jailns_vis_drop(old_eff);
	return (error);
}

int
jailns_vis_format(struct jail_ns *ns, struct sbuf *sb)
{
	struct jailns_vis *vis = NULL;
	u_int i;
	int error;

	jailns_lock_shared();
	if (ns->dead || (ns->flags & JAILNS_F_HAS_VIS) == 0) {
		error = ENOENT;
	} else {
		vis = ns->local_vis;
		if (vis != NULL)
			jailns_vis_hold(vis);
		error = 0;
	}
	jailns_unlock();
	if (error != 0 || vis == NULL)
		return (error);
	for (i = 0; i < vis->nrules; ++i) {
		char pbuf[5];
		u_int k = 0;
		uint8_t perms = vis->rules[i].perms;

		if (perms & JAILNS_VIS_R)
			pbuf[k++] = 'r';
		if (perms & JAILNS_VIS_W)
			pbuf[k++] = 'w';
		if (perms & JAILNS_VIS_X)
			pbuf[k++] = 'x';
		if (perms & JAILNS_VIS_C)
			pbuf[k++] = 'c';
		pbuf[k] = '\0';
		sbuf_printf(sb, "%s %s\n", vis->rules[i].path, pbuf);
	}
	jailns_vis_drop(vis);
	return (0);
}

int
jailns_vis_set(struct jail_ns *ns, const struct jailns_vis_spec *specs,
    u_int count, uint64_t expected_gen, struct ucred *cred)
{
	struct jailns_vis *vis, *old_local = NULL, *old_eff = NULL;
	int error;

	if (count > JAILNS_VIS_MAX_RULES)
		return (EINVAL);
	vis = jailns_vis_alloc(specs, count);
	jailns_lock_exclusive();
	if (ns->dead || (ns->flags & JAILNS_F_HAS_VIS) == 0) {
		error = ENOENT;
	} else if ((ns->flags & JAILNS_F_SEALED) != 0) {
		error = EROFS;
	} else if (!jailns_attr_can_write(&ns->attrs[JAILNS_ATTR_VISIBILITY],
	    cred)) {
		error = EACCES;
	} else if (expected_gen != 0 &&
	    ns->ctrl_gen[JAILNS_ATTR_VISIBILITY] != expected_gen) {
		error = EAGAIN;
	} else {
		if (ns->parent->eff_vis != NULL) {
			jailns_vis_hold(ns->parent->eff_vis);
			vis->parent = ns->parent->eff_vis;
		}
		old_local = ns->local_vis;
		old_eff = ns->eff_vis;
		ns->local_vis = vis;
		jailns_vis_hold(vis);
		ns->eff_vis = vis;
		++ns->ctrl_gen[JAILNS_ATTR_VISIBILITY];
		vis = NULL;
		error = 0;
	}
	jailns_unlock();
	if (vis != NULL)
		jailns_vis_drop(vis);
	if (old_local != NULL)
		jailns_vis_drop(old_local);
	if (old_eff != NULL)
		jailns_vis_drop(old_eff);
	return (error);
}

static struct jailns_vis *
jailns_vis_get_proc(struct thread *td)
{
	struct proc *p;
	struct jailns_vis *vis;

	if (td == NULL || (p = td->td_proc) == NULL)
		return (NULL);
	if (td->td_lwp != NULL && td->td_lwp->lwp_exec_vis != NULL) {
		vis = td->td_lwp->lwp_exec_vis;
		jailns_vis_hold(vis);
		return (vis);
	}
	spin_lock(&p->p_spin);
	vis = p->p_vis;
	if (vis != NULL)
		jailns_vis_hold(vis);
	spin_unlock(&p->p_spin);
	return (vis);
}

bool
jailns_vis_active(struct thread *td)
{
	struct proc *p;
	bool active;

	if (td == NULL || (p = td->td_proc) == NULL)
		return (false);
	if (td->td_lwp != NULL && td->td_lwp->lwp_exec_vis != NULL)
		return (true);
	spin_lock(&p->p_spin);
	active = p->p_vis != NULL;
	spin_unlock(&p->p_spin);
	return (active);
}

static bool
jailns_vis_rule_matches(const struct jailns_vis_rule *r, const char *path,
    size_t pathlen)
{
	if (r->pathlen == 1)
		return (true);
	if (pathlen < r->pathlen)
		return (false);
	if (bcmp(path, r->path, r->pathlen) != 0)
		return (false);
	return (pathlen == r->pathlen || path[r->pathlen] == '/');
}

static bool
jailns_vis_path_is_prefix(const char *path, size_t pathlen,
    const struct jailns_vis_rule *r)
{
	if (r->pathlen <= pathlen)
		return (false);
	if (pathlen == 1)
		return (true);
	return (bcmp(r->path, path, pathlen) == 0 && r->path[pathlen] == '/');
}

int
jailns_vis_resolve_path(struct nchandle *nch, struct nchandle *rootnch,
    int nch_locked, char *stackbuf, size_t stacksz, char **heapbufp,
    char **pathp)
{
	int error;

	*heapbufp = NULL;
	error = cache_nch_path(nch, rootnch, nch_locked, stackbuf, stacksz,
	    pathp);
	if (error == ERANGE) {
		*heapbufp = kmalloc(MAXPATHLEN, M_TEMP, M_WAITOK);
		error = cache_nch_path(nch, rootnch, nch_locked, *heapbufp,
		    MAXPATHLEN, pathp);
	}
	if (error != 0) {
		if (*heapbufp != NULL) {
			kfree(*heapbufp, M_TEMP);
			*heapbufp = NULL;
		}
		return (ENOENT);
	}
	return (0);
}

int
jailns_vis_check_nch(struct thread *td, struct nchandle *nch,
    struct nchandle *rootnch, int nch_locked, uint8_t req)
{
	struct jailns_vis *vis;
	const struct jailns_vis *v;
	char stackbuf[256];
	char *heapbuf, *path;
	size_t pathlen;
	bool allow_ancestor = (req & JAILNS_VIS_ANCESTOR) != 0;
	bool denied_perm = false;
	int error;

	req &= JAILNS_VIS_ALL;
	vis = jailns_vis_get_proc(td);
	if (vis == NULL)
		return (0);
	error = jailns_vis_resolve_path(nch, rootnch, nch_locked, stackbuf,
	    sizeof(stackbuf), &heapbuf, &path);
	if (error != 0) {
		if (heapbuf != NULL)
			kfree(heapbuf, M_TEMP);
		jailns_vis_drop(vis);
		return (ENOENT);
	}
	pathlen = strlen(path);
	error = 0;
	for (v = vis; v != NULL; v = v->parent) {
		uint16_t best_len = 0;
		uint8_t best_perms = 0;
		bool is_ancestor = false;
		u_int i;

		for (i = 0; i < v->nrules; ++i) {
			if (jailns_vis_rule_matches(&v->rules[i], path,
			    pathlen) && v->rules[i].pathlen > best_len) {
				best_len = v->rules[i].pathlen;
				best_perms = v->rules[i].perms;
			}
			if (allow_ancestor && jailns_vis_path_is_prefix(path,
			    pathlen, &v->rules[i]))
				is_ancestor = true;
		}
		if (best_len == 0) {
			if (is_ancestor)
				continue;
			error = ENOENT;
			break;
		}
		if ((best_perms & req) != req)
			denied_perm = true;
	}
	if (error == 0 && denied_perm)
		error = EACCES;
	if (heapbuf != NULL)
		kfree(heapbuf, M_TEMP);
	jailns_vis_drop(vis);
	return (error);
}

bool
jailns_vis_path_visible(struct thread *td, const char *path, size_t pathlen,
    uint8_t req)
{
	struct jailns_vis *vis;
	const struct jailns_vis *v;
	bool ok = true;

	vis = jailns_vis_get_proc(td);
	if (vis == NULL)
		return (true);
	for (v = vis; v != NULL; v = v->parent) {
		uint16_t best_len = 0;
		uint8_t best_perms = 0;
		u_int i;

		for (i = 0; i < v->nrules; ++i) {
			if (jailns_vis_rule_matches(&v->rules[i], path,
			    pathlen) && v->rules[i].pathlen > best_len) {
				best_len = v->rules[i].pathlen;
				best_perms = v->rules[i].perms;
			}
		}
		if (best_len == 0 || (best_perms & req) != req) {
			ok = false;
			break;
		}
	}
	jailns_vis_drop(vis);
	return (ok);
}

int
jailns_vis_check_pair(struct thread *td, const char *src_path,
    const char *dst_path, bool is_dir)
{
	struct jailns_vis *vis;
	const struct jailns_vis *v;
	size_t srclen, dstlen;
	int error = 0;

	vis = jailns_vis_get_proc(td);
	if (vis == NULL)
		return (0);
	srclen = strlen(src_path);
	dstlen = strlen(dst_path);
	for (v = vis; v != NULL; v = v->parent) {
		uint16_t src_best = 0, dst_best = 0;
		uint8_t src_perms = 0, dst_perms = 0;
		u_int i;

		for (i = 0; i < v->nrules; ++i) {
			const struct jailns_vis_rule *r = &v->rules[i];

			if (jailns_vis_rule_matches(r, src_path, srclen) &&
			    r->pathlen > src_best) {
				src_best = r->pathlen;
				src_perms = r->perms;
			}
			if (jailns_vis_rule_matches(r, dst_path, dstlen) &&
			    r->pathlen > dst_best) {
				dst_best = r->pathlen;
				dst_perms = r->perms;
			}
			if (is_dir &&
			    (jailns_vis_path_is_prefix(src_path, srclen, r) ||
			    jailns_vis_path_is_prefix(dst_path, dstlen, r))) {
				error = EXDEV;
				break;
			}
		}
		if (error != 0)
			break;
		if (src_best == 0 || dst_best == 0 || src_perms != dst_perms) {
			error = EXDEV;
			break;
		}
	}
	jailns_vis_drop(vis);
	return (error);
}

bool
jailns_vis_hide_eacces(struct thread *td, struct nchandle *nch,
    struct nchandle *rootnch, int nch_locked)
{
	struct jailns_vis *vis;
	const struct jailns_vis *v;
	char stackbuf[256];
	char *heapbuf, *path;
	size_t pathlen;
	bool hide = false;
	int error;

	vis = jailns_vis_get_proc(td);
	if (vis == NULL)
		return (false);
	error = jailns_vis_resolve_path(nch, rootnch, nch_locked, stackbuf,
	    sizeof(stackbuf), &heapbuf, &path);
	if (error != 0) {
		if (heapbuf != NULL)
			kfree(heapbuf, M_TEMP);
		jailns_vis_drop(vis);
		return (true);
	}
	pathlen = strlen(path);
	for (v = vis; v != NULL; v = v->parent) {
		bool visible = false;
		u_int i;

		for (i = 0; i < v->nrules; ++i) {
			if (jailns_vis_rule_matches(&v->rules[i], path,
			    pathlen) ||
			    jailns_vis_path_is_prefix(path, pathlen,
			    &v->rules[i])) {
				visible = true;
				break;
			}
		}
		if (!visible) {
			hide = true;
			break;
		}
	}
	if (heapbuf != NULL)
		kfree(heapbuf, M_TEMP);
	jailns_vis_drop(vis);
	return (hide);
}

bool
jailns_events_populated(const struct jail_ns *ns)
{
	bool populated;

	jailns_lock_shared();
	populated = ns->nlive != 0;
	jailns_unlock();
	return (populated);
}

static void
filt_jailns_detach(struct knote *kn)
{
	struct jail_ns *ns = (struct jail_ns *)kn->kn_hook;

	knote_remove(&ns->events.ki_note, kn);
	jailns_drop(ns);
}

static int
filt_jailns_vnode(struct knote *kn, long hint)
{
	if (kn->kn_sfflags & hint)
		kn->kn_fflags |= hint;
	return (kn->kn_fflags != 0);
}

static int
filt_jailns_except(struct knote *kn, long hint)
{
	if (hint != 0)
		kn->kn_fflags |= NOTE_OOB;
	return (kn->kn_fflags != 0);
}

static int
filt_jailns_ready(struct knote *kn, long hint)
{
	(void)kn;
	(void)hint;
	return (1);
}

static struct filterops jailns_vnode_filtops =
	{ FILTEROP_ISFD | FILTEROP_MPSAFE,
	  NULL, filt_jailns_detach, filt_jailns_vnode };
static struct filterops jailns_except_filtops =
	{ FILTEROP_ISFD | FILTEROP_MPSAFE,
	  NULL, filt_jailns_detach, filt_jailns_except };
static struct filterops jailns_ready_filtops =
	{ FILTEROP_ISFD | FILTEROP_MPSAFE,
	  NULL, filt_jailns_detach, filt_jailns_ready };

int
jailns_events_kqfilter(struct jail_ns *ns, struct knote *kn)
{
	switch (kn->kn_filter) {
	case EVFILT_VNODE:
		kn->kn_fop = &jailns_vnode_filtops;
		break;
	case EVFILT_EXCEPT:
		kn->kn_fop = &jailns_except_filtops;
		break;
	case EVFILT_READ:
	case EVFILT_WRITE:
		kn->kn_fop = &jailns_ready_filtops;
		break;
	default:
		return (EOPNOTSUPP);
	}
	jailns_hold(ns);
	kn->kn_hook = (caddr_t)ns;
	knote_insert(&ns->events.ki_note, kn);
	return (0);
}
