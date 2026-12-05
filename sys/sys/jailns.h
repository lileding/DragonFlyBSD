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

struct jail_ns;

/*
 * The hierarchy lock protects topology and dead flags.  It ranks after
 * every vnode and namecache lock, and releasing a namespace reference
 * never takes it.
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

/* Caller holds the hierarchy lock; results are valid until released. */
const char	*jailns_name(const struct jail_ns *);

#endif /* _SYS_JAILNS_H_ */
