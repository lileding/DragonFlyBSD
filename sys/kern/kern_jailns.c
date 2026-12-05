/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Management namespaces (jailns): the global namespace hierarchy.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/jailns.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mount.h>
#include <sys/refcount.h>
#include <sys/stat.h>
#include <sys/tree.h>
#include <sys/vnode.h>

static MALLOC_DEFINE(M_JAILNS, "jailns", "Jail management namespaces");

RB_HEAD(jailns_children, jail_ns);

struct jail_ns {
	struct jail_ns		*parent;
	RB_ENTRY(jail_ns)	sibling;
	struct jailns_children	children;
	u_int			refs;
	/* Active mounts keeping this node alive; hierarchy lock. */
	u_int			pins;
	/* Bumped on child create/destroy; hierarchy lock. */
	uint64_t		dirgen;
	/* Directory and controller permissions, protected by hierarchy lock. */
	struct jailns_attr	attrs[JAILNS_ATTR_COUNT];
	volatile int		dead;
	uint64_t		id;
	char			name[NAME_MAX + 1];
};

static struct lock jailns_hierarchy_lock =
    LOCK_INITIALIZER("jailns", 0, 0);

static const mode_t jailns_default_modes[JAILNS_ATTR_COUNT] = {
	[JAILNS_ATTR_DIR] =	0755,
};

static struct jail_ns jailns_root_node = {
	.children = RB_INITIALIZER(jailns_root_node.children),
	.refs = 1,
	.id = 0,
	.attrs = {
		[JAILNS_ATTR_DIR] =	{ 0, 0, 0755 },
	},
};

/* Protected by the exclusive hierarchy lock. */
static uint64_t jailns_next_id = 1;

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
jailns_hold(struct jail_ns *ns)
{
	refcount_acquire(&ns->refs);
}

void
jailns_drop(struct jail_ns *ns)
{
	struct jail_ns *parent;

	while (ns != NULL && refcount_release(&ns->refs)) {
		KKASSERT(ns != &jailns_root_node);
		KKASSERT(ns->dead);
		KKASSERT(RB_EMPTY(&ns->children));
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
	} else if (jailns_child_find(parent, name, namelen) != NULL) {
		error = EEXIST;
	} else {
		child->id = jailns_next_id++;
		child->parent = parent;
		jailns_hold(parent);
		RB_INSERT(jailns_children, &parent->children, child);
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
	int error;

	jailns_lock_exclusive();
	child = NULL;
	if (parent->dead) {
		error = ENOENT;
	} else if ((child = jailns_child_find(parent, name, namelen)) == NULL ||
	    (expected != NULL && child != expected)) {
		error = ENOENT;
	} else if (!RB_EMPTY(&child->children) || child->pins != 0) {
		error = EBUSY;
	} else {
		RB_REMOVE(jailns_children, &parent->children, child);
		child->dead = 1;
		++parent->dirgen;
		error = 0;
	}
	jailns_unlock();

	if (error == 0)
		*childp = child;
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
	jailns_unlock();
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
