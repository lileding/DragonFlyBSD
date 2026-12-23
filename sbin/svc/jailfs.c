/*
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 * 3. Neither the name of The DragonFly Project nor the names of its
 *    contributors may be used to endorse or promote products derived
 *    from this software without specific, prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE
 * COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT
 * OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include "svc.h"
#include <limits.h>

#define JAILFS_MOUNT_ROOT	"/var/run/jailfs"
#define JAILFS_SERVICES_DIR	"/var/run/jailfs/services"

static int
jailfs_is_dir(const char *path)
{
	struct statfs sfs;
	struct stat st;

	return (statfs(path, &sfs) == 0 &&
	    strcmp(sfs.f_fstypename, "jailfs") == 0 &&
	    lstat(path, &st) == 0 && S_ISDIR(st.st_mode));
}

static int
jailfs_pid_in_file(const char *path, pid_t self)
{
	struct statfs sfs;
	char buf[64], *endp;
	FILE *fp;
	int fd, found = 0;

	fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return (0);
	if (fstatfs(fd, &sfs) != 0 || strcmp(sfs.f_fstypename, "jailfs") != 0 ||
	    (fp = fdopen(fd, "r")) == NULL) {
		close(fd);
		return (0);
	}
	while (fgets(buf, sizeof(buf), fp) != NULL) {
		long v;
		errno = 0;
		v = strtol(buf, &endp, 10);
		if (errno == 0 && endp != buf &&
		    (*endp == '\n' || *endp == '\0') && v == (long)self) {
			found = 1;
			break;
		}
	}
	fclose(fp);
	return (found);
}

static int
jailfs_valid_name(const char *name)
{
	size_t i;

	if (name == NULL || name[0] == '\0' || strcmp(name, ".") == 0 ||
	    strcmp(name, "..") == 0 || strlen(name) >= NAME_MAX)
		return (0);
	for (i = 0; name[i] != '\0'; i++) {
		unsigned char c = (unsigned char)name[i];
		if (c == '/' || c < 0x21 || c == 0x7f)
			return (0);
	}
	return (1);
}

static int
jailfs_write_file_ex(const char *dir, const char *name, const char *data,
    int create)
{
	char path[PATH_MAX];
	size_t len = strlen(data), off = 0;
	ssize_t n;
	int fd, flags, serr;

	if ((size_t)snprintf(path, sizeof(path), "%s/%s", dir, name) >=
	    sizeof(path)) {
		errno = ENAMETOOLONG;
		return (-1);
	}
	flags = O_WRONLY | O_TRUNC | O_CLOEXEC | O_NOFOLLOW;
	if (create)
		flags |= O_CREAT;
	fd = open(path, flags, 0644);
	if (fd < 0)
		return (-1);
	while (off < len) {
		n = write(fd, data + off, len - off);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			serr = errno;
			close(fd);
			errno = serr;
			return (-1);
		}
		off += (size_t)n;
	}
	return (close(fd) == 0 ? 0 : -1);
}

int
jailfs_write_file(const char *dir, const char *name, const char *data)
{
	return (jailfs_write_file_ex(dir, name, data, 0));
}

static int
jailfs_create_file(const char *dir, const char *name, const char *data)
{
	return (jailfs_write_file_ex(dir, name, data, 1));
}

/*
 * Create a service namespace under parent.  Another service demon may
 * already own the plain name, so fall back to a unique one.
 */
static int
jailfs_mkdir_unique(const char *parent, const char *label, char *out,
    size_t outsz)
{
	pid_t self = getpid();
	int i, len;

	for (i = 0; i < 16; i++) {
		if (i == 0)
			len = snprintf(out, outsz, "%s/service.%s",
			    parent, label);
		else
			len = snprintf(out, outsz, "%s/service.%s-%ld-%d",
			    parent, label, (long)self, i);
		if (len < 0 || (size_t)len >= outsz) {
			errno = ENAMETOOLONG;
			return (-1);
		}
		if (mkdir(out, 0755) == 0) {
			(void)chmod(out, 0755);
			return (0);
		}
		if (errno != EEXIST)
			return (-1);
	}
	return (-1);
}

/*
 * True if jailfs is in use and the caller is not in the root namespace.
 */
int
jailfs_outside_root(void)
{
	return (jailfs_is_dir(JAILFS_MOUNT_ROOT) &&
	    !jailfs_pid_in_file(JAILFS_MOUNT_ROOT "/jail.pids", getpid()));
}

/*
 * Choose the namespace the service demon will run in: root services go to
 * the services directory, anything else stays where the caller is.
 */
static int
jailfs_default_parent(char *parent, size_t size)
{
	ssize_t len;

	if (geteuid() == 0 && jailfs_is_dir(JAILFS_SERVICES_DIR) &&
	    !jailfs_outside_root()) {
		strlcpy(parent, JAILFS_SERVICES_DIR, size);
		return (0);
	}
	len = readlink("/proc/curproc/jail", parent, size - 1);
	if (len <= 0 || (size_t)len >= size - 1)
		return (-1);
	parent[len] = '\0';
	if (!jailfs_is_dir(parent) || access(parent, W_OK | X_OK) != 0)
		return (-1);
	return (0);
}

/*
 * A symbolic link next to the pid file names the namespace of the service,
 * so that it can still be found when the service demon has been killed.
 */
static int
jailfs_link_path(const command_t *cmd, const char *label, char *buf,
    size_t size)
{
	int len;

	len = snprintf(buf, size, "%s/service.%s.ns", cmd->piddir, label);
	if (len < 0 || (size_t)len >= size) {
		errno = ENAMETOOLONG;
		return (-1);
	}
	return (0);
}

static int
jailfs_link_ns(const command_t *cmd, const char *nsdir)
{
	char link[PATH_MAX];

	if (jailfs_link_path(cmd, cmd->label, link, sizeof(link)) != 0)
		return (-1);
	if (unlink(link) != 0 && errno != ENOENT)
		return (-1);
	return (symlink(nsdir, link));
}

/*
 * Create the service namespace.  Without -J the service simply runs
 * untracked when no suitable parent is available.
 */
int
jailfs_init_ns(command_t *cmd)
{
	char parent[PATH_MAX], own[PATH_MAX];
	size_t len;

	if (cmd->jailfs_disabled)
		return (0);

	if (cmd->jailfs_parent != NULL) {
		if (!jailfs_valid_name(cmd->label)) {
			fprintf(cmd->fp, "label \"%s\" cannot name a jailfs "
			    "namespace\n", cmd->label);
			return (1);
		}
		len = strlcpy(parent, cmd->jailfs_parent, sizeof(parent));
		if (len >= sizeof(parent) || parent[0] != '/' ||
		    !jailfs_is_dir(parent)) {
			fprintf(cmd->fp,
			    "\"%s\" is not a jailfs namespace directory\n",
			    cmd->jailfs_parent);
			return (1);
		}
	} else if (!jailfs_valid_name(cmd->label) ||
	    jailfs_default_parent(parent, sizeof(parent)) != 0) {
		return (0);
	}
	len = strlen(parent);
	while (len > 1 && parent[len - 1] == '/')
		parent[--len] = '\0';

	if (jailfs_mkdir_unique(parent, cmd->label, own, sizeof(own)) != 0) {
		if (cmd->jailfs_parent == NULL)
			return (0);
		fprintf(cmd->fp, "unable to create a namespace in \"%s\": %s\n",
		    parent, strerror(errno));
		return (1);
	}
	if (sreplace_checked(&cmd->jailfs_parent, parent) != 0 ||
	    sreplace_checked(&cmd->jailfs_path, own) != 0 ||
	    sreplace_checked(&cmd->jailfs_active, own) != 0) {
		(void)rmdir(own);
		fprintf(cmd->fp, "out of memory for jailfs path\n");
		return (1);
	}
	if (jailfs_link_ns(cmd, own) != 0) {
		fprintf(cmd->fp, "unable to record namespace \"%s\": %s\n",
		    own, strerror(errno));
		(void)rmdir(own);
		return (1);
	}
	return (0);
}

/*
 * Move the service demon next to the service namespace, so that jail.kill
 * on the latter never hits the demon itself.
 */
int
jailfs_enter_parent(const command_t *cmd)
{
	if (cmd->jailfs_path == NULL)
		return (0);
	return (jailfs_enter_bare(cmd->jailfs_parent));
}

static int
jailfs_remove_run_paths(const char *rundir, const char *sbdir)
{
	char pbuf[PATH_MAX];

	if (sbdir != NULL)
		(void)rmdir(sbdir);
	if (rundir == NULL)
		return (0);
	if ((size_t)snprintf(pbuf, sizeof(pbuf), "%s/sb", rundir) < sizeof(pbuf))
		(void)rmdir(pbuf);
	if ((size_t)snprintf(pbuf, sizeof(pbuf), "%s/jail.root",
	    rundir) < sizeof(pbuf))
		(void)unlink(pbuf);
	if (rmdir(rundir) == 0 || errno == ENOENT)
		return (0);
	return (-1);
}

/*
 * Step to the next namespace in dir and append its name to path, whose
 * first len bytes name dir.  The path is shared by all levels of a walk.
 */
static int
jailfs_next_child(DIR *dir, char *path, size_t len)
{
	struct dirent *den;

	while ((den = readdir(dir)) != NULL) {
		if (den->d_type != DT_DIR || strcmp(den->d_name, ".") == 0 ||
		    strcmp(den->d_name, "..") == 0)
			continue;
		if ((size_t)snprintf(path + len, PATH_MAX - len, "/%s",
		    den->d_name) < PATH_MAX - len)
			return (1);
	}
	path[len] = '\0';
	return (0);
}

/*
 * Remove a namespace and everything below it, path is PATH_MAX bytes long.
 * Directory offsets shift when a namespace goes away, so start over until
 * nothing more can be removed.
 */
static int
jailfs_remove_tree(char *path)
{
	size_t len = strlen(path);
	DIR *dir;
	int removed;

	if ((dir = opendir(path)) != NULL) {
		do {
			removed = 0;
			rewinddir(dir);
			while (jailfs_next_child(dir, path, len)) {
				if (jailfs_remove_tree(path) == 0)
					removed = 1;
			}
		} while (removed);
		closedir(dir);
	}
	return (jailfs_remove_run_paths(path, NULL));
}

/*
 * Send SIGTERM to all processes in a namespace and below it.
 */
static void
jailfs_terminate_tree(char *path)
{
	size_t len = strlen(path);
	char buf[64];
	FILE *fp;
	DIR *dir;
	long pid;

	if ((size_t)snprintf(path + len, PATH_MAX - len, "/jail.pids") <
	    PATH_MAX - len && (fp = fopen(path, "re")) != NULL) {
		while (fgets(buf, sizeof(buf), fp) != NULL) {
			pid = strtol(buf, NULL, 10);
			/* It may have exited, the caller checks the result. */
			if (pid > 1 && pid != (long)getpid())
				(void)kill((pid_t)pid, SIGTERM);
		}
		fclose(fp);
	}
	path[len] = '\0';
	if ((dir = opendir(path)) != NULL) {
		while (jailfs_next_child(dir, path, len))
			jailfs_terminate_tree(path);
		closedir(dir);
	}
}

/*
 * Wait up to the given number of seconds for a namespace to become empty.
 */
static int
jailfs_wait_empty(const char *nsdir, int seconds)
{
	struct timespec now;
	time_t limit;

	clock_gettime(CLOCK_MONOTONIC, &now);
	limit = now.tv_sec + seconds;
	while (jailfs_is_populated(nsdir) != 0) {
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (now.tv_sec > limit)
			return (-1);
		usleep(50000);
	}
	return (0);
}

void
jailfs_cleanup_ns(command_t *cmd)
{
	char path[PATH_MAX];

	if (cmd->jailfs_path == NULL)
		return;
	if (strlcpy(path, cmd->jailfs_path, sizeof(path)) < sizeof(path))
		(void)jailfs_remove_tree(path);
	if (jailfs_link_path(cmd, cmd->label, path, sizeof(path)) == 0)
		(void)unlink(path);
}

/*
 * Stop what a service demon that has been killed left running, and remove
 * its namespace.  The caller holds the lock on the pid file, which proves
 * that the service demon is gone.
 */
int
jailfs_reclaim_ns(command_t *cmd, const char *label)
{
	char link[PATH_MAX], path[PATH_MAX], name[NAME_MAX + 1];
	const char *base;
	ssize_t n;
	int timo;

	if (jailfs_link_path(cmd, label, link, sizeof(link)) != 0)
		return (0);
	n = readlink(link, path, sizeof(path) - 1);
	if (n < 0) {
		if (errno == ENOENT)
			return (0);
		fprintf(cmd->fp, "Unable to read \"%s\": %s\n", link,
		    strerror(errno));
		return (1);
	}
	path[n] = '\0';

	/*
	 * Do not trust the link further than necessary.
	 */
	snprintf(name, sizeof(name), "service.%s", label);
	base = strrchr(path, '/');
	if (path[0] == '/' && strncmp(base + 1, name, strlen(name)) == 0 &&
	    (base[1 + strlen(name)] == '\0' || base[1 + strlen(name)] == '-') &&
	    jailfs_is_dir(path)) {
		if (jailfs_is_populated(path) != 0) {
			fprintf(cmd->fp, "Stopping what is left of %s\n",
			    label);
			fflush(cmd->fp);
			timo = (cmd->termkill_timo >= 0) ?
			    cmd->termkill_timo : 10;
			if (timo > 0) {
				jailfs_terminate_tree(path);
				(void)jailfs_wait_empty(path, timo);
			}
		}
		if (jailfs_is_populated(path) != 0 &&
		    (jailfs_kill_ns(path) != 0 ||
		     jailfs_wait_empty(path, 10) != 0)) {
			fprintf(cmd->fp, "Unable to stop what is left of %s "
			    "in \"%s\"\n", label, path);
			return (1);
		}
		(void)jailfs_remove_tree(path);
	}
	if (unlink(link) != 0) {
		fprintf(cmd->fp, "Unable to remove \"%s\": %s\n", link,
		    strerror(errno));
		return (1);
	}
	return (0);
}

int
jailfs_is_populated(const char *nsdir)
{
	char path[PATH_MAX], buf[128], *endp;
	FILE *fp;
	int fd, pop = -1;

	if (nsdir == NULL)
		return (0);
	if ((size_t)snprintf(path, sizeof(path), "%s/jail.events", nsdir) >=
	    sizeof(path))
		return (-1);
	fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return (errno == ENOENT ? 0 : -1);
	fp = fdopen(fd, "r");
	if (fp == NULL) {
		close(fd);
		return (-1);
	}
	while (fgets(buf, sizeof(buf), fp) != NULL) {
		long v;
		if (strncmp(buf, "populated ", 10) == 0) {
			errno = 0;
			v = strtol(buf + 10, &endp, 10);
			if (errno == 0 && endp != buf + 10 &&
			    (*endp == '\n' || *endp == '\0'))
				pop = (v > 0) ? 1 : 0;
			break;
		}
	}
	if (ferror(fp))
		pop = -1;
	fclose(fp);
	return (pop);
}

int
jailfs_kill_ns(const char *nsdir)
{
	if (nsdir == NULL)
		return (0);
	if (jailfs_write_file(nsdir, "jail.kill", "1\n") != 0 &&
	    errno != ENOENT)
		return (-1);
	return (0);
}

int
jailfs_enter_bare(const char *nsdir)
{
	return (jailfs_write_file(nsdir, "jail.pids", "0\n"));
}

int
jailfs_has_exec_boundary(const command_t *cmd)
{
	return (cmd->jaildir != NULL || cmd->jailfs_caps != NULL ||
	    cmd->jailfs_vis != NULL || cmd->jailfs_iso != NULL);
}

int
jailfs_has_boundary(const command_t *cmd)
{
	return (jailfs_has_exec_boundary(cmd) || cmd->jailfs_conf != NULL ||
	    cmd->jailfs_ipv4 != NULL || cmd->jailfs_ipv6 != NULL);
}

static int
jailfs_uses_sb(const command_t *cmd)
{
	return (cmd->jaildir != NULL &&
	    (cmd->uid_mode || cmd->gid_mode || cmd->ngroups > 0) &&
	    (cmd->jailfs_caps != NULL || cmd->jailfs_vis != NULL));
}

int
jailfs_prepare_run(command_t *cmd, FILE *fp)
{
	char runpath[PATH_MAX], sbpath[PATH_MAX], pbuf[PATH_MAX];
	char *confbuf = NULL, *new_active = NULL, *new_sb = NULL;
	int attempt, ok = 0;

	if (cmd->jailfs_path == NULL || !jailfs_has_boundary(cmd))
		return (0);

	for (attempt = 0; attempt < 16; attempt++) {
		++cmd->jailfs_seq;
		if ((size_t)snprintf(runpath, sizeof(runpath), "%s/run-%u",
		    cmd->jailfs_path, cmd->jailfs_seq) >= sizeof(runpath)) {
			fprintf(fp, "svc %s: jailfs run path too long\n",
			    cmd->label);
			return (1);
		}
		if (mkdir(runpath, 0755) == 0) {
			(void)chmod(runpath, 0755);
			ok = 1;
			break;
		}
		if (errno != EEXIST) {
			fprintf(fp, "svc %s: mkdir %s: %s\n",
			    cmd->label, runpath, strerror(errno));
			return (1);
		}
	}
	if (!ok) {
		fprintf(fp, "svc %s: unable to allocate run namespace\n",
		    cmd->label);
		return (1);
	}

	if (asprintf(&confbuf, "%s%s%s%s%s%s%stransient = 1\n",
	    cmd->jailfs_ipv4 ? "ipv4 = " : "",
	    cmd->jailfs_ipv4 ? cmd->jailfs_ipv4 : "",
	    cmd->jailfs_ipv4 ? "\n" : "",
	    cmd->jailfs_ipv6 ? "ipv6 = " : "",
	    cmd->jailfs_ipv6 ? cmd->jailfs_ipv6 : "",
	    cmd->jailfs_ipv6 ? "\n" : "",
	    cmd->jailfs_conf ? cmd->jailfs_conf : "") < 0) {
		jailfs_remove_run_paths(runpath, NULL);
		return (1);
	}
	if (jailfs_create_file(runpath, "jail.conf", confbuf) != 0) {
		fprintf(fp, "svc %s: jail.conf: %s\n", cmd->label,
		    strerror(errno));
		free(confbuf);
		jailfs_remove_run_paths(runpath, NULL);
		return (1);
	}
	free(confbuf);

	if (cmd->jailfs_iso != NULL &&
	    jailfs_create_file(runpath, "jail.isolation",
	    cmd->jailfs_iso) != 0) {
		fprintf(fp, "svc %s: jail.isolation: %s\n", cmd->label,
		    strerror(errno));
		jailfs_remove_run_paths(runpath, NULL);
		return (1);
	}

	sbpath[0] = '\0';
	if (jailfs_uses_sb(cmd)) {
		uid_t tuid = cmd->uid_mode ? cmd->pwent.pw_uid : geteuid();
		gid_t tgid = cmd->gid_mode ? cmd->grent.gr_gid :
		    (cmd->uid_mode ? cmd->pwent.pw_gid : getegid());

		if (jailfs_create_file(runpath, "jail.root",
		    cmd->jaildir) != 0) {
			fprintf(fp, "svc %s: jail.root: %s\n", cmd->label,
			    strerror(errno));
			jailfs_remove_run_paths(runpath, NULL);
			return (1);
		}
		if ((size_t)snprintf(sbpath, sizeof(sbpath), "%s/sb",
		    runpath) >= sizeof(sbpath) || mkdir(sbpath, 0755) != 0) {
			fprintf(fp, "svc %s: mkdir sb: %s\n", cmd->label,
			    strerror(errno));
			jailfs_remove_run_paths(runpath, NULL);
			return (1);
		}
		(void)chmod(sbpath, 0755);
		if (jailfs_create_file(sbpath, "jail.conf",
		    "transient = 1\n") != 0 ||
		    (cmd->jailfs_caps != NULL &&
		     jailfs_create_file(sbpath, "jail.capability",
		     cmd->jailfs_caps) != 0) ||
		    (cmd->jailfs_vis != NULL &&
		     jailfs_create_file(sbpath, "jail.visibility",
		     cmd->jailfs_vis) != 0) ||
		    (size_t)snprintf(pbuf, sizeof(pbuf), "%s/jail.exec",
		    sbpath) >= sizeof(pbuf) ||
		    chown(pbuf, tuid, tgid) != 0 || chmod(pbuf, 0600) != 0) {
			fprintf(fp, "svc %s: setup sb: %s\n", cmd->label,
			    strerror(errno));
			jailfs_remove_run_paths(runpath, sbpath);
			return (1);
		}
		new_sb = strdup(sbpath);
		if (new_sb == NULL) {
			fprintf(fp, "svc %s: out of memory\n", cmd->label);
			jailfs_remove_run_paths(runpath, sbpath);
			return (1);
		}
	} else {
		if (cmd->jailfs_caps != NULL &&
		    jailfs_create_file(runpath, "jail.capability",
		    cmd->jailfs_caps) != 0) {
			fprintf(fp, "svc %s: jail.capability: %s\n",
			    cmd->label, strerror(errno));
			jailfs_remove_run_paths(runpath, NULL);
			return (1);
		}
		if (cmd->jailfs_vis != NULL &&
		    jailfs_create_file(runpath, "jail.visibility",
		    cmd->jailfs_vis) != 0) {
			fprintf(fp, "svc %s: jail.visibility: %s\n",
			    cmd->label, strerror(errno));
			jailfs_remove_run_paths(runpath, NULL);
			return (1);
		}
		if (cmd->jaildir != NULL &&
		    jailfs_create_file(runpath, "jail.root",
		    cmd->jaildir) != 0) {
			fprintf(fp, "svc %s: jail.root: %s\n", cmd->label,
			    strerror(errno));
			jailfs_remove_run_paths(runpath, NULL);
			return (1);
		}
	}

	new_active = strdup(runpath);
	if (new_active == NULL) {
		fprintf(fp, "svc %s: out of memory\n", cmd->label);
		free(new_sb);
		jailfs_remove_run_paths(runpath, sbpath[0] ? sbpath : NULL);
		return (1);
	}
	free(cmd->jailfs_sb);
	cmd->jailfs_sb = new_sb;
	free(cmd->jailfs_active);
	cmd->jailfs_active = new_active;
	return (0);
}

void
jailfs_abort_run(command_t *cmd)
{
	if (cmd->jailfs_active != NULL && cmd->jailfs_path != NULL &&
	    strcmp(cmd->jailfs_active, cmd->jailfs_path) != 0) {
		if (jailfs_remove_run_paths(cmd->jailfs_active,
		    cmd->jailfs_sb) == 0) {
			if (sreplace_checked(&cmd->jailfs_active,
			    cmd->jailfs_path) == 0)
				sreplace(&cmd->jailfs_sb, NULL);
		}
	} else {
		sreplace(&cmd->jailfs_sb, NULL);
	}
}

void
jailfs_finish_run(command_t *cmd)
{
	if (cmd->jailfs_active != NULL && cmd->jailfs_path != NULL &&
	    strcmp(cmd->jailfs_active, cmd->jailfs_path) != 0 &&
	    jailfs_is_populated(cmd->jailfs_active) == 0)
		jailfs_abort_run(cmd);
}

static int
jailfs_read_jid(const char *nsdir, int *jidp)
{
	char path[PATH_MAX], buf[64], *endp;
	ssize_t n;
	long v;
	int fd;

	if ((size_t)snprintf(path, sizeof(path), "%s/jail.id", nsdir) >=
	    sizeof(path)) {
		errno = ENAMETOOLONG;
		return (-1);
	}
	fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return (-1);
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0) {
		errno = EINVAL;
		return (-1);
	}
	buf[n] = '\0';
	errno = 0;
	v = strtol(buf, &endp, 10);
	if (errno != 0 || endp == buf || v <= 0 || v > INT_MAX) {
		errno = EINVAL;
		return (-1);
	}
	*jidp = (int)v;
	return (0);
}

int
jailfs_child_enter(command_t *cmd, int *sbfdp)
{
	char pbuf[PATH_MAX];
	int jid, fd;

	*sbfdp = -1;
	if (cmd->jailfs_active == NULL)
		return (0);
	if (!jailfs_has_exec_boundary(cmd))
		return (jailfs_enter_bare(cmd->jailfs_active));
	if (cmd->jaildir != NULL &&
	    (cmd->uid_mode || cmd->gid_mode || cmd->ngroups > 0)) {
		if (cmd->jailfs_sb != NULL) {
			if ((size_t)snprintf(pbuf, sizeof(pbuf),
			    "%s/jail.exec", cmd->jailfs_sb) >= sizeof(pbuf)) {
				errno = ENAMETOOLONG;
				return (-1);
			}
			fd = open(pbuf,
			    O_WRONLY | O_TRUNC | O_CLOEXEC | O_NOFOLLOW);
			if (fd < 0)
				return (-1);
			*sbfdp = fd;
		}
		if (jailfs_read_jid(cmd->jailfs_active, &jid) != 0 ||
		    jail_attach(jid) != 0) {
			int serr = errno;
			if (*sbfdp >= 0) {
				close(*sbfdp);
				*sbfdp = -1;
			}
			errno = serr;
			return (-1);
		}
		return (0);
	}
	return (jailfs_write_file(cmd->jailfs_active, "jail.exec", "1\n"));
}

int
jailfs_child_finish_sb(int sbfd)
{
	const char data[] = "1\n";
	size_t off = 0, len = sizeof(data) - 1;
	ssize_t n;

	if (sbfd < 0)
		return (0);
	while (off < len) {
		n = write(sbfd, data + off, len - off);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			close(sbfd);
			return (-1);
		}
		off += (size_t)n;
	}
	return (close(sbfd) == 0 ? 0 : -1);
}
