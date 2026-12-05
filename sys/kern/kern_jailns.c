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
#include <sys/refcount.h>
#include <sys/tree.h>

static MALLOC_DEFINE(M_JAILNS, "jailns", "Jail management namespaces");

RB_HEAD(jailns_children, jail_ns);

struct jail_ns {
	struct jail_ns		*parent;
	RB_ENTRY(jail_ns)	sibling;
	struct jailns_children	children;
	u_int			refs;
	/* Directory and controller permissions, protected by hierarchy lock. */
	struct jailns_attr	attrs[JAILNS_ATTR_COUNT];
	volatile int		dead;
	uint64_t		id;
	char			name[NAME_MAX + 1];
};

static struct lock jailns_hierarchy_lock =
    LOCK_INITIALIZER("jailns", 0, 0);

static struct jail_ns jailns_root_node = {
	.children = RB_INITIALIZER(jailns_root_node.children),
	.refs = 1,
	.id = 0,
	.attrs = {
		[JAILNS_ATTR_DIR] =	{ 0, 0, 0755 },
	},
};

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

int
jailns_getattr(struct jail_ns *ns, u_int slot, struct jailns_attr *attrp)
{
	KKASSERT(slot < JAILNS_ATTR_COUNT);
	jailns_lock_shared();
	*attrp = ns->attrs[slot];
	jailns_unlock();
	return (0);
}
