/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * DragonFly jailfs: controller interface table.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/jailns.h>
#include <sys/kernel.h>
#include <sys/proc.h>
#include <sys/sbuf.h>

#include "jailfs.h"

typedef bool (*jailfs_ctrl_present_t)(const struct jail_ns *);
typedef int (*jailfs_ctrl_create_t)(struct jail_ns *, struct ucred *);
typedef int (*jailfs_ctrl_remove_t)(struct jail_ns *, struct ucred *);
typedef int (*jailfs_ctrl_load_t)(struct jail_ns *, struct sbuf *);
typedef int (*jailfs_ctrl_store_t)(struct jail_ns *, const char *, size_t,
	struct ucred *, pid_t, uint64_t);

struct jailfs_ctrl_desc {
	const char		*name;
	u_int			 attr_slot;
	size_t			 store_limit;
	bool			 nonroot;
	jailfs_ctrl_present_t	 present;
	jailfs_ctrl_create_t	 create;
	jailfs_ctrl_remove_t	 remove;
	jailfs_ctrl_load_t	 load;
	jailfs_ctrl_store_t	 store;
};

static int jailfs_load_pids(struct jail_ns *, struct sbuf *);

static const struct jailfs_ctrl_desc jailfs_ctrls[] = {
	{
		.name = "jail.pids",
		.attr_slot = JAILNS_ATTR_PIDS,
		.store_limit = 128,
		.nonroot = false,
		.load = jailfs_load_pids,
	},
};

CTASSERT(nitems(jailfs_ctrls) == JAILFS_CTRL_COUNT);

const char *
jailfs_ctrl_name(u_int index)
{
	KKASSERT(index < nitems(jailfs_ctrls));
	return (jailfs_ctrls[index].name);
}

u_int
jailfs_ctrl_attr_slot(u_int index)
{
	KKASSERT(index < nitems(jailfs_ctrls));
	return (jailfs_ctrls[index].attr_slot);
}

bool
jailfs_ctrl_readable(u_int index)
{
	KKASSERT(index < nitems(jailfs_ctrls));
	return (jailfs_ctrls[index].load != NULL);
}

bool
jailfs_ctrl_writable(u_int index)
{
	KKASSERT(index < nitems(jailfs_ctrls));
	return (jailfs_ctrls[index].store != NULL);
}

size_t
jailfs_ctrl_store_limit(u_int index)
{
	KKASSERT(index < nitems(jailfs_ctrls));
	return (jailfs_ctrls[index].store_limit);
}

int
jailfs_ctrl_find(const char *name, size_t namelen)
{
	u_int index;

	for (index = 0; index < nitems(jailfs_ctrls); ++index) {
		if (strlen(jailfs_ctrls[index].name) == namelen &&
		    bcmp(jailfs_ctrls[index].name, name, namelen) == 0)
			return ((int)index);
	}
	return (-1);
}

bool
jailfs_ctrl_present(u_int index, const struct jail_ns *ns)
{
	const struct jailfs_ctrl_desc *desc;

	KKASSERT(index < nitems(jailfs_ctrls));
	desc = &jailfs_ctrls[index];
	if (desc->nonroot && jailns_is_root(ns))
		return (false);
	if (desc->present != NULL)
		return (desc->present(ns));
	return (true);
}

int
jailfs_ctrl_create(u_int index, struct jail_ns *ns, struct ucred *cred)
{
	const struct jailfs_ctrl_desc *desc;

	KKASSERT(index < nitems(jailfs_ctrls));
	desc = &jailfs_ctrls[index];
	return (desc->create == NULL ? EOPNOTSUPP : desc->create(ns, cred));
}

int
jailfs_ctrl_remove(u_int index, struct jail_ns *ns, struct ucred *cred)
{
	const struct jailfs_ctrl_desc *desc;

	KKASSERT(index < nitems(jailfs_ctrls));
	desc = &jailfs_ctrls[index];
	return (desc->remove == NULL ? EOPNOTSUPP : desc->remove(ns, cred));
}

int
jailfs_ctrl_load(u_int index, struct jail_ns *ns, struct sbuf *sb)
{
	const struct jailfs_ctrl_desc *desc;

	KKASSERT(index < nitems(jailfs_ctrls));
	desc = &jailfs_ctrls[index];
	return (desc->load == NULL ? EPERM : desc->load(ns, sb));
}

int
jailfs_ctrl_store(u_int index, struct jail_ns *ns, const char *buffer,
    size_t length, struct ucred *cred, pid_t caller_pid,
    uint64_t caller_forkid)
{
	const struct jailfs_ctrl_desc *desc;

	KKASSERT(index < nitems(jailfs_ctrls));
	desc = &jailfs_ctrls[index];
	return (desc->store == NULL ? EPERM :
	    desc->store(ns, buffer, length, cred, caller_pid, caller_forkid));
}

static int
jailfs_load_pids(struct jail_ns *ns, struct sbuf *sb)
{
	pid_t *pids;
	u_int count, index;

	jailns_procs_snapshot(ns, &pids, &count);
	for (index = 0; index < count; ++index)
		sbuf_printf(sb, "%d\n", (int)pids[index]);
	jailns_procs_free(pids);
	return (0);
}
