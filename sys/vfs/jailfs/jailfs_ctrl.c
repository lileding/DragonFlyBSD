/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * DragonFly jailfs: controller interface table.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/jail.h>
#include <sys/jailns.h>
#include <sys/caps.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/sbuf.h>
#include <sys/socket.h>
#include <netinet/in.h>

#include "jailfs.h"

typedef bool (*jailfs_ctrl_present_t)(const struct jail_ns *);
typedef int (*jailfs_ctrl_create_t)(struct jail_ns *, struct ucred *);
typedef int (*jailfs_ctrl_remove_t)(struct jail_ns *, struct ucred *);
typedef int (*jailfs_ctrl_load_t)(struct jail_ns *, struct sbuf *);
typedef int (*jailfs_ctrl_store_t)(struct jail_ns *, const char *, size_t,
	const struct jailfs_store_ctx *);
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

static int jailfs_load_capability(struct jail_ns *, struct sbuf *);
static int jailfs_store_capability(struct jail_ns *, const char *, size_t,
	const struct jailfs_store_ctx *);
static int jailfs_load_conf(struct jail_ns *, struct sbuf *);
static int jailfs_store_conf(struct jail_ns *, const char *, size_t,
	const struct jailfs_store_ctx *);
static int jailfs_load_events(struct jail_ns *, struct sbuf *);
static int jailfs_load_exec(struct jail_ns *, struct sbuf *);
static int jailfs_store_exec(struct jail_ns *, const char *, size_t,
	const struct jailfs_store_ctx *);
static int jailfs_load_id(struct jail_ns *, struct sbuf *);
static int jailfs_load_isolation(struct jail_ns *, struct sbuf *);
static int jailfs_store_isolation(struct jail_ns *, const char *, size_t,
	const struct jailfs_store_ctx *);
static int jailfs_load_pids(struct jail_ns *, struct sbuf *);
static int jailfs_store_pids(struct jail_ns *, const char *, size_t,
	const struct jailfs_store_ctx *);
static int jailfs_load_root(struct jail_ns *, struct sbuf *);
static int jailfs_store_root(struct jail_ns *, const char *, size_t,
	const struct jailfs_store_ctx *);
static int jailfs_store_kill(struct jail_ns *, const char *, size_t,
	const struct jailfs_store_ctx *);
static int jailfs_store_visibility(struct jail_ns *, const char *, size_t,
	const struct jailfs_store_ctx *);

static const struct jailfs_ctrl_desc jailfs_ctrls[] = {
	{
		.name = "jail.capability",
		.attr_slot = JAILNS_ATTR_CAPABILITY,
		.store_limit = 4096,
		.nonroot = true,
		.is_static = true,
		.present = jailns_cap_present,
		.create = jailns_cap_create,
		.remove = jailns_cap_remove,
		.load = jailfs_load_capability,
		.store = jailfs_store_capability,
	},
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
		.name = "jail.exec",
		.attr_slot = JAILNS_ATTR_EXEC,
		.store_limit = 128,
		.nonroot = true,
		.present = jailns_exec_present,
		.load = jailfs_load_exec,
		.store = jailfs_store_exec,
	},
	{
		.name = "jail.id",
		.attr_slot = JAILNS_ATTR_ID,
		.store_limit = 0,
		.nonroot = true,
		.present = jailns_id_present,
		.load = jailfs_load_id,
	},
	{
		.name = "jail.isolation",
		.attr_slot = JAILNS_ATTR_ISOLATION,
		.store_limit = 512,
		.nonroot = true,
		.is_static = true,
		.present = jailns_iso_present,
		.create = jailns_iso_create,
		.remove = jailns_iso_remove,
		.load = jailfs_load_isolation,
		.store = jailfs_store_isolation,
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
	{
		.name = "jail.root",
		.attr_slot = JAILNS_ATTR_ROOT,
		.store_limit = MAXPATHLEN,
		.nonroot = true,
		.is_static = true,
		.present = jailns_root_present,
		.create = jailns_root_create,
		.remove = jailns_root_remove,
		.load = jailfs_load_root,
		.store = jailfs_store_root,
	},
	{
		.name = "jail.visibility",
		.attr_slot = JAILNS_ATTR_VISIBILITY,
		.store_limit = 16384,
		.nonroot = true,
		.is_static = true,
		.present = jailns_vis_present,
		.create = jailns_vis_create,
		.remove = jailns_vis_remove,
		.load = jailns_vis_format,
		.store = jailfs_store_visibility,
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
    size_t length, const struct jailfs_store_ctx *ctx)
{
	const struct jailfs_ctrl_desc *desc;

	KKASSERT(index < nitems(jailfs_ctrls));
	desc = &jailfs_ctrls[index];
	return (desc->store == NULL ? EPERM :
	    desc->store(ns, buffer, length, ctx));
}

int
jailfs_ctrl_kqfilter(u_int index, struct jail_ns *ns, struct knote *kn)
{
	const struct jailfs_ctrl_desc *desc;

	KKASSERT(index < nitems(jailfs_ctrls));
	desc = &jailfs_ctrls[index];
	return (desc->kqfilter == NULL ? EOPNOTSUPP : desc->kqfilter(ns, kn));
}

static const struct {
	const char	*name;
	int		 cap;
} jailfs_cap_names[] = {
	{ "restricted_root",	SYSCAP_RESTRICTEDROOT },
	{ "sensitive_root",	SYSCAP_SENSITIVEROOT },
	{ "noexec",		SYSCAP_NOEXEC },
	{ "nocred",		SYSCAP_NOCRED },
	{ "nojail",		SYSCAP_NOJAIL },
	{ "nonet",		SYSCAP_NONET },
	{ "nonet_sensitive",	SYSCAP_NONET_SENSITIVE },
	{ "novfs",		SYSCAP_NOVFS },
	{ "novfs_sensitive",	SYSCAP_NOVFS_SENSITIVE },
	{ "nomount",		SYSCAP_NOMOUNT },
	{ "noipc",		SYSCAP_NOIPC },
	{ "nodriver",		SYSCAP_NODRIVER },
	{ "novm_mlock",		SYSCAP_NOVM_MLOCK },
	{ "novm_resident",	SYSCAP_NOVM_RESIDENT },
	{ "nocpuctl_wrmsr",	SYSCAP_NOCPUCTL_WRMSR },
	{ "nocpuctl_update",	SYSCAP_NOCPUCTL_UPDATE },
	{ "noacct",		SYSCAP_NOACCT },
	{ "nokenv_wr",		SYSCAP_NOKENV_WR },
	{ "nokld",		SYSCAP_NOKLD },
	{ "nokern_wr",		SYSCAP_NOKERN_WR },
	{ "noreboot",		SYSCAP_NOREBOOT },
	{ "noproc_trespass",	SYSCAP_NOPROC_TRESPASS },
	{ "noproc_setlogin",	SYSCAP_NOPROC_SETLOGIN },
	{ "noproc_setrlimit",	SYSCAP_NOPROC_SETRLIMIT },
	{ "nosysctl_wr",	SYSCAP_NOSYSCTL_WR },
	{ "novarsym_sys",	SYSCAP_NOVARSYM_SYS },
	{ "nosethostname",	SYSCAP_NOSETHOSTNAME },
	{ "noquota_wr",		SYSCAP_NOQUOTA_WR },
	{ "nodebug_unpriv",	SYSCAP_NODEBUG_UNPRIV },
	{ "nosettime",		SYSCAP_NOSETTIME },
	{ "nosched",		SYSCAP_NOSCHED },
	{ "nosched_cpuset",	SYSCAP_NOSCHED_CPUSET },
	{ "novarsym_user",	SYSCAP_NOVARSYM_USER },
	{ "noexec_suid",	SYSCAP_NOEXEC_SUID },
	{ "noexec_sgid",	SYSCAP_NOEXEC_SGID },
	{ "nocred_setuid",	SYSCAP_NOCRED_SETUID },
	{ "nocred_setgid",	SYSCAP_NOCRED_SETGID },
	{ "nocred_seteuid",	SYSCAP_NOCRED_SETEUID },
	{ "nocred_setegid",	SYSCAP_NOCRED_SETEGID },
	{ "nocred_setreuid",	SYSCAP_NOCRED_SETREUID },
	{ "nocred_setregid",	SYSCAP_NOCRED_SETREGID },
	{ "nocred_setresuid",	SYSCAP_NOCRED_SETRESUID },
	{ "nocred_setresgid",	SYSCAP_NOCRED_SETRESGID },
	{ "nocred_setgroups",	SYSCAP_NOCRED_SETGROUPS },
	{ "nojail_create",	SYSCAP_NOJAIL_CREATE },
	{ "nojail_attach",	SYSCAP_NOJAIL_ATTACH },
	{ "nonet_resport",	SYSCAP_NONET_RESPORT },
	{ "nonet_raw",		SYSCAP_NONET_RAW },
	{ "nonet_ifconfig",	SYSCAP_NONET_IFCONFIG },
	{ "nonet_route",	SYSCAP_NONET_ROUTE },
	{ "nonet_lagg",		SYSCAP_NONET_LAGG },
	{ "nonet_netgraph",	SYSCAP_NONET_NETGRAPH },
	{ "nonet_bt_raw",	SYSCAP_NONET_BT_RAW },
	{ "nonet_wifi",		SYSCAP_NONET_WIFI },
	{ "novfs_sysflags",	SYSCAP_NOVFS_SYSFLAGS },
	{ "novfs_chown",	SYSCAP_NOVFS_CHOWN },
	{ "novfs_chmod",	SYSCAP_NOVFS_CHMOD },
	{ "novfs_link",		SYSCAP_NOVFS_LINK },
	{ "novfs_chflags_dev",	SYSCAP_NOVFS_CHFLAGS_DEV },
	{ "novfs_setattr",	SYSCAP_NOVFS_SETATTR },
	{ "novfs_setgid",	SYSCAP_NOVFS_SETGID },
	{ "novfs_generation",	SYSCAP_NOVFS_GENERATION },
	{ "novfs_retainsugid",	SYSCAP_NOVFS_RETAINSUGID },
	{ "novfs_mknod_bad",	SYSCAP_NOVFS_MKNOD_BAD },
	{ "novfs_mknod_wht",	SYSCAP_NOVFS_MKNOD_WHT },
	{ "novfs_mknod_dir",	SYSCAP_NOVFS_MKNOD_DIR },
	{ "novfs_mknod_dev",	SYSCAP_NOVFS_MKNOD_DEV },
	{ "novfs_ioctl",	SYSCAP_NOVFS_IOCTL },
	{ "novfs_chroot",	SYSCAP_NOVFS_CHROOT },
	{ "novfs_revoke",	SYSCAP_NOVFS_REVOKE },
	{ "nomount_nullfs",	SYSCAP_NOMOUNT_NULLFS },
	{ "nomount_devfs",	SYSCAP_NOMOUNT_DEVFS },
	{ "nomount_tmpfs",	SYSCAP_NOMOUNT_TMPFS },
	{ "nomount_umount",	SYSCAP_NOMOUNT_UMOUNT },
	{ "nomount_fuse",	SYSCAP_NOMOUNT_FUSE },
	{ "nomount_procfs",	SYSCAP_NOMOUNT_PROCFS },
	{ "noipc_sysv",		SYSCAP_NOIPC_SYSV },
	{ "noipc_mqueue",	SYSCAP_NOIPC_MQUEUE },
};

static int
jailfs_cap_find(const char *tok, size_t len)
{
	u_int i;

	for (i = 0; i < nitems(jailfs_cap_names); ++i) {
		if (strlen(jailfs_cap_names[i].name) == len &&
		    bcmp(jailfs_cap_names[i].name, tok, len) == 0)
			return (jailfs_cap_names[i].cap);
	}
	return (-1);
}

static int
jailfs_load_capability(struct jail_ns *ns, struct sbuf *sb)
{
	__syscaps_t caps;
	u_int i;
	int cap, error;

	error = jailns_cap_get(ns, &caps);
	if (error != 0)
		return (error);
	for (i = 0; i < nitems(jailfs_cap_names); ++i) {
		cap = jailfs_cap_names[i].cap;
		if (((caps.caps[__SYSCAP_INDEX(cap)] >>
		    __SYSCAP_SHIFT(cap)) & __SYSCAP_BITS_MASK) != 0)
			sbuf_printf(sb, "%s\n", jailfs_cap_names[i].name);
	}
	return (0);
}

static int
jailfs_store_capability(struct jail_ns *ns, const char *buffer, size_t length,
    const struct jailfs_store_ctx *ctx)
{
	__syscaps_t caps;
	size_t pos = 0;

	bzero(&caps, sizeof(caps));
	while (pos < length) {
		size_t line_start = pos, line_end, p, tok;

		while (pos < length && buffer[pos] != '\n')
			++pos;
		line_end = pos;
		if (pos < length && buffer[pos] == '\n')
			++pos;
		for (p = line_start; p < line_end; ++p) {
			if (buffer[p] == '#') {
				line_end = p;
				break;
			}
		}
		p = line_start;
		while (p < line_end) {
			int cap;

			while (p < line_end && (buffer[p] == ' ' ||
			    buffer[p] == '\t' || buffer[p] == '\r'))
				++p;
			if (p >= line_end)
				break;
			tok = p;
			while (p < line_end && buffer[p] != ' ' &&
			    buffer[p] != '\t' && buffer[p] != '\r')
				++p;
			cap = jailfs_cap_find(buffer + tok, p - tok);
			if (cap < 0)
				return (EINVAL);
			caps.caps[__SYSCAP_INDEX(cap)] |=
			    (__syscapelm_t)__SYSCAP_ALL << __SYSCAP_SHIFT(cap);
		}
	}
	return (jailns_cap_set(ns, &caps, ctx->open_gen, ctx->cred));
}

static int
jailfs_load_isolation(struct jail_ns *ns, struct sbuf *sb)
{
	uint32_t flags;
	int error;

	error = jailns_iso_get(ns, &flags);
	if (error != 0)
		return (error);
	if ((flags & JAILNS_ISO_PROC) != 0)
		sbuf_cat(sb, "proc\n");
	return (0);
}

static int
jailfs_store_isolation(struct jail_ns *ns, const char *buffer, size_t length,
    const struct jailfs_store_ctx *ctx)
{
	uint32_t flags = 0;
	size_t pos = 0;

	while (pos < length) {
		size_t line_start = pos, line_end, p, tok;

		while (pos < length && buffer[pos] != '\n')
			++pos;
		line_end = pos;
		if (pos < length && buffer[pos] == '\n')
			++pos;
		for (p = line_start; p < line_end; ++p) {
			if (buffer[p] == '#') {
				line_end = p;
				break;
			}
		}
		p = line_start;
		while (p < line_end) {
			while (p < line_end && (buffer[p] == ' ' ||
			    buffer[p] == '\t' || buffer[p] == '\r'))
				++p;
			if (p >= line_end)
				break;
			tok = p;
			while (p < line_end && buffer[p] != ' ' &&
			    buffer[p] != '\t' && buffer[p] != '\r')
				++p;
			if (p - tok == 4 && bcmp(buffer + tok, "proc", 4) == 0)
				flags |= JAILNS_ISO_PROC;
			else
				return (EINVAL);
		}
	}
	return (jailns_iso_set(ns, flags, ctx->open_gen, ctx->cred));
}

static const struct {
	const char	*name;
	u_int		 bit;
} jailfs_prison_cap_names[] = {
	{ "allow_set_hostname",		PRISON_CAP_SYS_SET_HOSTNAME },
	{ "allow_sysvipc",		PRISON_CAP_SYS_SYSVIPC },
	{ "allow_raw_sockets",		PRISON_CAP_NET_RAW_SOCKETS },
	{ "allow_listen_override",	PRISON_CAP_NET_LISTEN_OVERRIDE },
	{ "allow_chflags",		PRISON_CAP_VFS_CHFLAGS },
	{ "allow_mount_nullfs",		PRISON_CAP_VFS_MOUNT_NULLFS },
	{ "allow_mount_tmpfs",		PRISON_CAP_VFS_MOUNT_TMPFS },
	{ "allow_mount_devfs",		PRISON_CAP_VFS_MOUNT_DEVFS },
	{ "allow_mount_procfs",		PRISON_CAP_VFS_MOUNT_PROCFS },
	{ "allow_mount_fusefs",		PRISON_CAP_VFS_MOUNT_FUSEFS },
	{ "socket_unixiproute_only",	PRISON_CAP_NET_UNIXIPROUTE },
};

static void
jailfs_format_ipv6(const struct in6_addr *addr, char *buf, size_t bufsz)
{
	uint16_t w[8];
	int i, best_s = -1, best_len = 0, cur_s = -1, cur_len = 0;
	size_t off = 0;

	for (i = 0; i < 8; ++i) {
		w[i] = ((uint16_t)addr->s6_addr[2 * i] << 8) |
		    addr->s6_addr[2 * i + 1];
		if (w[i] == 0) {
			if (cur_s < 0)
				cur_s = i;
			if (++cur_len > best_len) {
				best_s = cur_s;
				best_len = cur_len;
			}
		} else {
			cur_s = -1;
			cur_len = 0;
		}
	}
	if (best_len < 2)
		best_s = -1;
	for (i = 0; i < 8 && off < bufsz; ++i) {
		if (i == best_s) {
			off += ksnprintf(buf + off, bufsz - off, "::");
			i += best_len - 1;
			continue;
		}
		if (i > 0 && !(best_s >= 0 && i == best_s + best_len))
			off += ksnprintf(buf + off, bufsz - off, ":");
		off += ksnprintf(buf + off, bufsz - off, "%x", w[i]);
	}
}

static void
jailfs_format_conf_ips(struct sbuf *sb, const struct jailns_conf *conf,
    sa_family_t af, const char *key)
{
	char ipbuf[INET6_ADDRSTRLEN];
	u_int i;
	bool first = true;

	for (i = 0; i < conf->nips; ++i) {
		if (conf->ips[i].ss_family != af)
			continue;
		if (af == AF_INET) {
			const struct sockaddr_in *s4 =
			    (const struct sockaddr_in *)&conf->ips[i];
			kinet_ntoa(s4->sin_addr, ipbuf);
		} else {
			const struct sockaddr_in6 *s6 =
			    (const struct sockaddr_in6 *)&conf->ips[i];
			jailfs_format_ipv6(&s6->sin6_addr, ipbuf,
			    sizeof(ipbuf));
		}
		sbuf_printf(sb, "%s%s", first ? key : ", ", ipbuf);
		first = false;
	}
	if (!first)
		sbuf_putc(sb, '\n');
}

static void
jailfs_format_conf_host(struct sbuf *sb, const char *host)
{
	const u_char *p;

	sbuf_cat(sb, "hostname = ");
	for (p = (const u_char *)host; *p != '\0'; ++p) {
		if (*p == '\\')
			sbuf_cat(sb, "\\\\");
		else if (*p <= 0x20 || *p >= 0x7f || *p == '#')
			sbuf_printf(sb, "\\x%02x", *p);
		else
			sbuf_putc(sb, (int)*p);
	}
	sbuf_putc(sb, '\n');
}

static int
jailfs_hex_digit(char c)
{
	if (c >= '0' && c <= '9')
		return (c - '0');
	if (c >= 'a' && c <= 'f')
		return (c - 'a' + 10);
	if (c >= 'A' && c <= 'F')
		return (c - 'A' + 10);
	return (-1);
}

static int
jailfs_parse_conf_host(const char *s, size_t len, char *out, size_t outsz)
{
	size_t i = 0, o = 0;

	if (len == 0)
		return (EINVAL);
	while (i < len) {
		u_char ch = (u_char)s[i++];

		if (o + 1 >= outsz)
			return (EINVAL);
		if (ch == '\\') {
			if (i >= len)
				return (EINVAL);
			if (s[i] == '\\') {
				++i;
				out[o++] = '\\';
			} else if (s[i] == 'x' && i + 2 < len) {
				int hi = jailfs_hex_digit(s[i + 1]);
				int lo = jailfs_hex_digit(s[i + 2]);
				int val;

				if (hi < 0 || lo < 0)
					return (EINVAL);
				val = (hi << 4) | lo;
				if (val == 0)
					return (EINVAL);
				out[o++] = (char)(u_char)val;
				i += 3;
			} else {
				return (EINVAL);
			}
		} else if (ch <= 0x20 || ch >= 0x7f || ch == '#') {
			return (EINVAL);
		} else {
			out[o++] = (char)ch;
		}
	}
	out[o] = '\0';
	return (o > 0 ? 0 : EINVAL);
}

static int
jailfs_load_conf(struct jail_ns *ns, struct sbuf *sb)
{
	struct jailns_conf conf;
	u_int i;
	int error;

	error = jailns_conf_get(ns, &conf);
	if (error != 0)
		return (error);
	if ((conf.flags & JAILNS_CONF_F_TRANSIENT) != 0)
		sbuf_printf(sb, "transient = 1\n");
	if ((conf.flags & JAILNS_CONF_F_INIT) != 0)
		sbuf_printf(sb, "init = 1\n");
	if ((conf.flags & JAILNS_CONF_F_HOST) != 0 && conf.host[0] != '\0')
		jailfs_format_conf_host(sb, conf.host);
	jailfs_format_conf_ips(sb, &conf, AF_INET, "ipv4 = ");
	jailfs_format_conf_ips(sb, &conf, AF_INET6, "ipv6 = ");
	for (i = 0; i < nitems(jailfs_prison_cap_names); ++i) {
		uint64_t bit = 1ULL << jailfs_prison_cap_names[i].bit;

		if ((conf.caps_mask & bit) != 0)
			sbuf_printf(sb, "%s = %d\n",
			    jailfs_prison_cap_names[i].name,
			    (conf.caps_val & bit) != 0 ? 1 : 0);
	}
	jailns_conf_free(&conf);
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
jailfs_parse_ipv4(const char *s, size_t len, struct in_addr *out)
{
	uint32_t octets[4];
	size_t p = 0;
	int i;

	for (i = 0; i < 4; ++i) {
		uint32_t v = 0;
		size_t start = p;

		while (p < len && s[p] >= '0' && s[p] <= '9') {
			v = v * 10 + (uint32_t)(s[p] - '0');
			if (v > 255)
				return (EINVAL);
			++p;
		}
		if (p == start || (p - start > 1 && s[start] == '0'))
			return (EINVAL);
		octets[i] = v;
		if (i < 3) {
			if (p >= len || s[p] != '.')
				return (EINVAL);
			++p;
		}
	}
	if (p != len)
		return (EINVAL);
	out->s_addr = htonl((octets[0] << 24) | (octets[1] << 16) |
	    (octets[2] << 8) | octets[3]);
	return (0);
}

static int
jailfs_parse_ipv6(const char *s, size_t len, struct in6_addr *out)
{
	uint16_t words[8];
	int nwords = 0, colonp = -1, i;
	size_t p = 0;

	if (len < 2)
		return (EINVAL);
	if (s[0] == ':') {
		if (s[1] != ':')
			return (EINVAL);
		colonp = 0;
		p = 2;
	}
	while (p < len) {
		struct in_addr v4;
		size_t start = p;
		uint32_t val = 0;

		if (nwords >= 8)
			return (EINVAL);
		while (p < len && s[p] != ':' && s[p] != '.') {
			char c = s[p];
			uint32_t d;

			if (c >= '0' && c <= '9')
				d = (uint32_t)(c - '0');
			else if (c >= 'a' && c <= 'f')
				d = (uint32_t)(c - 'a' + 10);
			else if (c >= 'A' && c <= 'F')
				d = (uint32_t)(c - 'A' + 10);
			else
				return (EINVAL);
			if (p - start >= 4)
				return (EINVAL);
			val = (val << 4) | d;
			++p;
		}
		if (p < len && s[p] == '.') {
			if (nwords > 6 ||
			    jailfs_parse_ipv4(s + start, len - start, &v4) != 0)
				return (EINVAL);
			words[nwords++] = ntohl(v4.s_addr) >> 16;
			words[nwords++] = ntohl(v4.s_addr) & 0xffff;
			p = len;
			break;
		}
		if (p == start)
			return (EINVAL);
		words[nwords++] = (uint16_t)val;
		if (p == len)
			break;
		++p;	/* skip ':' */
		if (p == len)
			return (EINVAL);
		if (s[p] == ':') {
			if (colonp >= 0)
				return (EINVAL);
			colonp = nwords;
			++p;
		}
	}
	if (colonp >= 0) {
		int fill = 8 - nwords;

		if (fill <= 0)
			return (EINVAL);
		for (i = nwords - 1; i >= colonp; --i)
			words[i + fill] = words[i];
		for (i = 0; i < fill; ++i)
			words[colonp + i] = 0;
	} else if (nwords != 8) {
		return (EINVAL);
	}
	for (i = 0; i < 8; ++i) {
		out->s6_addr[2 * i] = (uint8_t)(words[i] >> 8);
		out->s6_addr[2 * i + 1] = (uint8_t)(words[i] & 0xff);
	}
	return (0);
}

static int
jailfs_parse_conf_ips(const char *val, size_t vlen, sa_family_t af,
    struct sockaddr_storage *ips, u_int *nipsp)
{
	u_int i, kept = 0;
	size_t p = 0;

	for (i = 0; i < *nipsp; ++i) {
		if (ips[i].ss_family != af)
			ips[kept++] = ips[i];
	}
	*nipsp = kept;
	if (vlen == 0)
		return (0);
	for (;;) {
		size_t s = p, e;
		struct sockaddr_storage ss;

		while (p < vlen && val[p] != ',')
			++p;
		e = p;
		jailfs_trim_span(val, &s, &e);
		if (s == e || *nipsp >= JAILNS_CONF_MAX_IPS)
			return (EINVAL);
		bzero(&ss, sizeof(ss));
		if (af == AF_INET) {
			struct sockaddr_in *s4 = (struct sockaddr_in *)&ss;
			s4->sin_len = sizeof(*s4);
			s4->sin_family = AF_INET;
			if (jailfs_parse_ipv4(val + s, e - s,
			    &s4->sin_addr) != 0)
				return (EINVAL);
		} else {
			struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)&ss;
			s6->sin6_len = sizeof(*s6);
			s6->sin6_family = AF_INET6;
			if (jailfs_parse_ipv6(val + s, e - s,
			    &s6->sin6_addr) != 0)
				return (EINVAL);
		}
		ips[(*nipsp)++] = ss;
		if (p == vlen)
			break;
		++p;	/* skip ',' */
	}
	return (0);
}

static int
jailfs_store_conf(struct jail_ns *ns, const char *buffer, size_t length,
    const struct jailfs_store_ctx *ctx)
{
	struct jailns_conf conf;
	struct sockaddr_storage *ips;
	size_t pos = 0;
	int error = 0;

	bzero(&conf, sizeof(conf));
	ips = kmalloc(sizeof(*ips) * JAILNS_CONF_MAX_IPS, M_JAILFS, M_WAITOK);
	conf.ips = ips;
	while (pos < length && error == 0) {
		size_t line_start = pos, line_end, eq;
		size_t ks, ke, vs, ve, klen, vlen;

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
		if (eq == line_end) {
			error = EINVAL;
			break;
		}
		ks = line_start;
		ke = eq;
		vs = eq + 1;
		ve = line_end;
		jailfs_trim_span(buffer, &ks, &ke);
		jailfs_trim_span(buffer, &vs, &ve);
		klen = ke - ks;
		vlen = ve - vs;
		if (klen == 9 && bcmp(buffer + ks, "transient", 9) == 0) {
			if (vlen == 1 && buffer[vs] == '0')
				conf.flags &= ~JAILNS_CONF_F_TRANSIENT;
			else if (vlen == 1 && buffer[vs] == '1')
				conf.flags |= JAILNS_CONF_F_TRANSIENT;
			else
				error = EINVAL;
		} else if (klen == 4 && bcmp(buffer + ks, "init", 4) == 0) {
			if (vlen == 1 && buffer[vs] == '0')
				conf.flags &= ~JAILNS_CONF_F_INIT;
			else if (vlen == 1 && buffer[vs] == '1')
				conf.flags |= JAILNS_CONF_F_INIT;
			else
				error = EINVAL;
		} else if (klen == 8 && bcmp(buffer + ks, "hostname", 8) == 0) {
			error = jailfs_parse_conf_host(buffer + vs, vlen,
			    conf.host, sizeof(conf.host));
			if (error == 0)
				conf.flags |= JAILNS_CONF_F_HOST;
		} else if (klen == 4 && bcmp(buffer + ks, "ipv4", 4) == 0) {
			error = jailfs_parse_conf_ips(buffer + vs, vlen,
			    AF_INET, ips, &conf.nips);
			if (error == 0)
				conf.flags = vlen > 0 ?
				    (conf.flags | JAILNS_CONF_F_IPV4) :
				    (conf.flags & ~JAILNS_CONF_F_IPV4);
		} else if (klen == 4 && bcmp(buffer + ks, "ipv6", 4) == 0) {
			error = jailfs_parse_conf_ips(buffer + vs, vlen,
			    AF_INET6, ips, &conf.nips);
			if (error == 0)
				conf.flags = vlen > 0 ?
				    (conf.flags | JAILNS_CONF_F_IPV6) :
				    (conf.flags & ~JAILNS_CONF_F_IPV6);
		} else {
			u_int i;
			bool found = false;

			for (i = 0; i < nitems(jailfs_prison_cap_names); ++i) {
				const char *nm = jailfs_prison_cap_names[i].name;
				uint64_t bit =
				    1ULL << jailfs_prison_cap_names[i].bit;

				if (strlen(nm) != klen ||
				    bcmp(nm, buffer + ks, klen) != 0)
					continue;
				found = true;
				if (vlen == 1 && buffer[vs] == '0') {
					conf.caps_mask |= bit;
					conf.caps_val &= ~bit;
				} else if (vlen == 1 && buffer[vs] == '1') {
					conf.caps_mask |= bit;
					conf.caps_val |= bit;
				} else {
					error = EINVAL;
				}
				break;
			}
			if (!found)
				error = EINVAL;
		}
	}
	if (error == 0)
		error = jailns_conf_set(ns, &conf, ctx->open_gen, ctx->cred);
	kfree(ips, M_JAILFS);
	return (error);
}

static int
jailfs_load_events(struct jail_ns *ns, struct sbuf *sb)
{
	sbuf_printf(sb, "populated %d\n",
	    jailns_events_populated(ns) ? 1 : 0);
	return (0);
}

static int
jailfs_load_exec(struct jail_ns *ns, struct sbuf *sb)
{
	sbuf_printf(sb, "%d\n", jailns_exec_is_armed(ns) ? 1 : 0);
	return (0);
}

static int
jailfs_load_id(struct jail_ns *ns, struct sbuf *sb)
{
	int jid, error;

	error = jailns_id_get(ns, &jid);
	if (error != 0)
		return (error);
	sbuf_printf(sb, "%d\n", jid);
	return (0);
}

static int
jailfs_load_root(struct jail_ns *ns, struct sbuf *sb)
{
	char *buf;
	int error;

	buf = kmalloc(MAXPATHLEN, M_JAILFS, M_WAITOK);
	error = jailns_root_get(ns, buf, MAXPATHLEN);
	if (error == 0 && buf[0] != '\0')
		sbuf_printf(sb, "%s\n", buf);
	kfree(buf, M_JAILFS);
	return (error);
}

static int
jailfs_store_root(struct jail_ns *ns, const char *buffer, size_t length,
    const struct jailfs_store_ctx *ctx)
{
	size_t s = 0, e = length, i;

	while (s < e && (buffer[s] == ' ' || buffer[s] == '\t' ||
	    buffer[s] == '\n' || buffer[s] == '\r'))
		++s;
	while (e > s && (buffer[e - 1] == ' ' || buffer[e - 1] == '\t' ||
	    buffer[e - 1] == '\n' || buffer[e - 1] == '\r'))
		--e;
	for (i = s; i < e; ++i) {
		if (buffer[i] == '\n' || buffer[i] == '\r' ||
		    buffer[i] == '\0')
			return (EINVAL);
	}
	return (jailns_root_set(ns, buffer + s, e - s, ctx->open_gen,
	    ctx->cred));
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
    const struct jailfs_store_ctx *ctx)
{
	uint64_t value;
	int error;

	error = jailfs_parse_uint(buffer, length, (uint64_t)PID_MAX, &value);
	if (error != 0)
		return (EINVAL);
	return (jailns_proc_migrate(ns, (pid_t)value, ctx->cred,
	    ctx->caller_pid, ctx->caller_forkid, ctx->writer_ns));
}

static int
jailfs_normalize_vis_path(const char *src, size_t srclen, char *dst,
    size_t dstcap, uint16_t *outlenp)
{
	size_t i = 0, out = 0;

	if (srclen == 0 || src[0] != '/')
		return (EINVAL);
	while (i < srclen) {
		size_t start, clen;

		while (i < srclen && src[i] == '/')
			++i;
		if (i >= srclen)
			break;
		start = i;
		while (i < srclen && src[i] != '/') {
			if (src[i] == '\0')
				return (EINVAL);
			++i;
		}
		clen = i - start;
		if ((clen == 1 && src[start] == '.') ||
		    (clen == 2 && src[start] == '.' && src[start + 1] == '.'))
			return (EINVAL);
		if (out + 1 + clen >= MAXPATHLEN || out + 1 + clen >= dstcap)
			return (ENAMETOOLONG);
		dst[out++] = '/';
		bcopy(src + start, dst + out, clen);
		out += clen;
	}
	if (out == 0) {
		if (dstcap < 2)
			return (ENAMETOOLONG);
		dst[out++] = '/';
	}
	dst[out] = '\0';
	*outlenp = (uint16_t)out;
	return (0);
}

static int
jailfs_parse_vis_perms(const char *s, size_t len, uint8_t *permsp)
{
	uint8_t perms = 0;
	size_t i;

	if (len == 0)
		return (EINVAL);
	for (i = 0; i < len; ++i) {
		switch (s[i]) {
		case 'r':
			perms |= JAILNS_VIS_R;
			break;
		case 'w':
			perms |= JAILNS_VIS_W;
			break;
		case 'x':
			perms |= JAILNS_VIS_X;
			break;
		case 'c':
			perms |= JAILNS_VIS_C;
			break;
		default:
			return (EINVAL);
		}
	}
	*permsp = perms;
	return (0);
}

static int
jailfs_store_visibility(struct jail_ns *ns, const char *buffer, size_t length,
    const struct jailfs_store_ctx *ctx)
{
	struct jailns_vis_spec *specs;
	char *pathbuf;
	size_t pos = 0, used = 0, bufcap;
	u_int count = 0;
	int error = 0;

	specs = kmalloc(sizeof(*specs) * JAILNS_VIS_MAX_RULES, M_JAILFS,
	    M_WAITOK);
	bufcap = length + 4;
	pathbuf = kmalloc(bufcap, M_JAILFS, M_WAITOK);

	while (pos < length && error == 0) {
		size_t ls = pos, le, p, p_start, p_len, m_start, m_len;
		uint16_t nlen;
		uint8_t perms;
		u_int idx;

		while (pos < length && buffer[pos] != '\n')
			++pos;
		le = pos;
		if (pos < length && buffer[pos] == '\n')
			++pos;
		for (p = ls; p < le; ++p) {
			if (buffer[p] == '#') {
				le = p;
				break;
			}
		}
		jailfs_trim_span(buffer, &ls, &le);
		if (ls == le)
			continue;
		p = ls;
		p_start = p;
		while (p < le && buffer[p] != ' ' && buffer[p] != '\t')
			++p;
		p_len = p - p_start;
		while (p < le && (buffer[p] == ' ' || buffer[p] == '\t'))
			++p;
		m_start = p;
		while (p < le && buffer[p] != ' ' && buffer[p] != '\t')
			++p;
		m_len = p - m_start;
		if (m_len == 0 || p != le) {
			error = EINVAL;
			break;
		}
		error = jailfs_normalize_vis_path(buffer + p_start, p_len,
		    pathbuf + used, bufcap - used, &nlen);
		if (error == 0)
			error = jailfs_parse_vis_perms(buffer + m_start,
			    m_len, &perms);
		if (error != 0)
			break;
		for (idx = 0; idx < count; ++idx) {
			if (specs[idx].pathlen == nlen &&
			    bcmp(specs[idx].path, pathbuf + used, nlen) == 0) {
				specs[idx].perms = perms;
				break;
			}
		}
		if (idx == count) {
			if (count >= JAILNS_VIS_MAX_RULES) {
				error = EINVAL;
				break;
			}
			specs[count].path = pathbuf + used;
			specs[count].pathlen = nlen;
			specs[count].perms = perms;
			++count;
			used += (size_t)nlen + 1;
		}
	}
	if (error == 0)
		error = jailns_vis_set(ns, specs, count, ctx->open_gen,
		    ctx->cred);
	kfree(pathbuf, M_JAILFS);
	kfree(specs, M_JAILFS);
	return (error);
}

static int
jailfs_store_exec(struct jail_ns *ns, const char *buffer, size_t length,
    const struct jailfs_store_ctx *ctx)
{
	uint64_t value;
	int error;

	error = jailfs_parse_uint(buffer, length, 1, &value);
	if (error != 0)
		return (EINVAL);
	return (jailns_exec_set(ns, value != 0, ctx->cred, ctx->caller_pid,
	    ctx->caller_forkid, ctx->writer_ns));
}

static int
jailfs_store_kill(struct jail_ns *ns, const char *buffer, size_t length,
    const struct jailfs_store_ctx *ctx)
{
	uint64_t value;
	int error;

	(void)ctx;
	error = jailfs_parse_uint(buffer, length, 1, &value);
	if (error != 0 || value != 1)
		return (EINVAL);
	return (jailns_kill(ns));
}
