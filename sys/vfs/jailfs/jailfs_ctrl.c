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
typedef int (*jailfs_ctrl_kqfilter_t)(struct jail_ns *, struct knote *);

struct jailfs_ctrl_desc {
	const char		*name;
	u_int			 attr_slot;
	size_t			 store_limit;
	bool			 nonroot;
	bool			 is_static;
	bool			 notify;
	jailfs_ctrl_present_t	 present;
	jailfs_ctrl_create_t	 create;
	jailfs_ctrl_remove_t	 remove;
	jailfs_ctrl_load_t	 load;
	jailfs_ctrl_store_t	 store;
	jailfs_ctrl_kqfilter_t	 kqfilter;
};

static int jailfs_load_conf(struct jail_ns *, struct sbuf *);
static int jailfs_store_conf(struct jail_ns *, const char *, size_t,
	struct ucred *, pid_t, uint64_t);
static int jailfs_load_events(struct jail_ns *, struct sbuf *);
static int jailfs_load_pids(struct jail_ns *, struct sbuf *);
static int jailfs_store_pids(struct jail_ns *, const char *, size_t,
	struct ucred *, pid_t, uint64_t);
static int jailfs_store_kill(struct jail_ns *, const char *, size_t,
	struct ucred *, pid_t, uint64_t);

static const struct jailfs_ctrl_desc jailfs_ctrls[] = {
	{
		.name = "jail.conf",
		.attr_slot = JAILNS_ATTR_CONF,
		.store_limit = 4096,
		.nonroot = true,
		.is_static = true,
		.present = jailns_conf_present,
		.create = jailns_conf_create,
		.remove = jailns_conf_remove,
		.load = jailfs_load_conf,
		.store = jailfs_store_conf,
	},
	{
		.name = "jail.events",
		.attr_slot = JAILNS_ATTR_EVENTS,
		.store_limit = 0,
		.nonroot = true,
		.notify = true,
		.load = jailfs_load_events,
		.kqfilter = jailns_events_kqfilter,
	},
	{
		.name = "jail.kill",
		.attr_slot = JAILNS_ATTR_KILL,
		.store_limit = 128,
		.nonroot = true,
		.store = jailfs_store_kill,
	},
	{
		.name = "jail.pids",
		.attr_slot = JAILNS_ATTR_PIDS,
		.store_limit = 128,
		.nonroot = false,
		.load = jailfs_load_pids,
		.store = jailfs_store_pids,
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

bool
jailfs_ctrl_is_static(u_int index)
{
	KKASSERT(index < nitems(jailfs_ctrls));
	return (jailfs_ctrls[index].is_static);
}

bool
jailfs_ctrl_notifies(u_int index)
{
	KKASSERT(index < nitems(jailfs_ctrls));
	return (jailfs_ctrls[index].notify);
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

int
jailfs_ctrl_kqfilter(u_int index, struct jail_ns *ns, struct knote *kn)
{
	const struct jailfs_ctrl_desc *desc;

	KKASSERT(index < nitems(jailfs_ctrls));
	desc = &jailfs_ctrls[index];
	return (desc->kqfilter == NULL ? EOPNOTSUPP : desc->kqfilter(ns, kn));
}

static int
jailfs_load_conf(struct jail_ns *ns, struct sbuf *sb)
{
	bool transient;
	int error;

	error = jailns_conf_get_transient(ns, &transient);
	if (error != 0)
		return (error);
	if (transient)
		sbuf_printf(sb, "transient = 1\n");
	return (0);
}

static void
jailfs_trim_span(const char *buf, size_t *startp, size_t *endp)
{
	size_t s = *startp, e = *endp;

	while (s < e && (buf[s] == ' ' || buf[s] == '\t' || buf[s] == '\r'))
		++s;
	while (e > s && (buf[e - 1] == ' ' || buf[e - 1] == '\t' ||
	    buf[e - 1] == '\r'))
		--e;
	*startp = s;
	*endp = e;
}

static int
jailfs_store_conf(struct jail_ns *ns, const char *buffer, size_t length,
    struct ucred *cred, pid_t caller_pid, uint64_t caller_forkid)
{
	bool transient = false;
	size_t pos = 0;

	(void)caller_pid;
	(void)caller_forkid;
	while (pos < length) {
		size_t line_start = pos, line_end, eq;
		size_t ks, ke, vs, ve;

		while (pos < length && buffer[pos] != '\n')
			++pos;
		line_end = pos;
		if (pos < length && buffer[pos] == '\n')
			++pos;
		for (eq = line_start; eq < line_end; ++eq) {
			if (buffer[eq] == '#') {
				line_end = eq;
				break;
			}
		}
		jailfs_trim_span(buffer, &line_start, &line_end);
		if (line_start == line_end)
			continue;
		for (eq = line_start; eq < line_end; ++eq) {
			if (buffer[eq] == '=')
				break;
		}
		if (eq == line_end)
			return (EINVAL);
		ks = line_start;
		ke = eq;
		vs = eq + 1;
		ve = line_end;
		jailfs_trim_span(buffer, &ks, &ke);
		jailfs_trim_span(buffer, &vs, &ve);
		if (ke - ks == 9 && bcmp(buffer + ks, "transient", 9) == 0) {
			if (ve - vs == 1 && buffer[vs] == '0')
				transient = false;
			else if (ve - vs == 1 && buffer[vs] == '1')
				transient = true;
			else
				return (EINVAL);
		} else {
			return (EINVAL);
		}
	}
	return (jailns_conf_set_transient(ns, transient, cred));
}

static int
jailfs_load_events(struct jail_ns *ns, struct sbuf *sb)
{
	sbuf_printf(sb, "populated %d\n",
	    jailns_events_populated(ns) ? 1 : 0);
	return (0);
}

static bool
jailfs_is_space(char c)
{
	return (c == ' ' || c == '\t' || c == '\n' || c == '\r');
}

static int
jailfs_parse_uint(const char *buffer, size_t length, uint64_t limit,
    uint64_t *valuep)
{
	uint64_t value = 0;
	size_t pos = 0;
	bool digits = false;

	while (pos < length && jailfs_is_space(buffer[pos]))
		++pos;
	while (pos < length && buffer[pos] >= '0' && buffer[pos] <= '9') {
		u_int digit = (u_int)(buffer[pos] - '0');

		if (value > (limit - digit) / 10)
			return (ERANGE);
		value = value * 10 + digit;
		digits = true;
		++pos;
	}
	if (!digits)
		return (EINVAL);
	while (pos < length && jailfs_is_space(buffer[pos]))
		++pos;
	if (pos != length)
		return (EINVAL);
	*valuep = value;
	return (0);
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

static int
jailfs_store_pids(struct jail_ns *ns, const char *buffer, size_t length,
    struct ucred *cred, pid_t caller_pid, uint64_t caller_forkid)
{
	uint64_t value;
	int error;

	error = jailfs_parse_uint(buffer, length, (uint64_t)PID_MAX, &value);
	if (error != 0)
		return (EINVAL);
	return (jailns_proc_migrate(ns, (pid_t)value, cred, caller_pid,
	    caller_forkid));
}

static int
jailfs_store_kill(struct jail_ns *ns, const char *buffer, size_t length,
    struct ucred *cred, pid_t caller_pid, uint64_t caller_forkid)
{
	uint64_t value;
	int error;

	(void)cred;
	(void)caller_pid;
	(void)caller_forkid;
	error = jailfs_parse_uint(buffer, length, 1, &value);
	if (error != 0 || value != 1)
		return (EINVAL);
	return (jailns_kill(ns));
}
