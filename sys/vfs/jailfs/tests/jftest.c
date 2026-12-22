/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * jftest: helper for jailfs regression tests.
 */
#include <sys/types.h>
#include <sys/caps.h>
#include <sys/event.h>
#include <sys/ipc.h>
#include <sys/jail.h>
#include <sys/kinfo.h>
#include <sys/lwp.h>
#include <sys/mman.h>
#include <sys/msg.h>
#include <sys/procctl.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/ttycom.h>
#include <sys/un.h>
#include <sys/varsym.h>
#include <sys/wait.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef REAPER_STAT_NORELEASE
#define REAPER_STAT_NORELEASE	0x00000004
#endif

static void
usage(void)
{
	fprintf(stderr,
	    "usage:\n"
	    "  jftest write <file> <text>\n"
	    "  jftest append <file> <text>\n"
	    "  jftest open-close <file>\n"
	    "  jftest split-commit <file> <pid> <checkfile>\n"
	    "  jftest read-reload <file> <pid> <target_pids>\n"
	    "  jftest write-hold <file> <text>\n"
	    "  jftest wait kqueue|poll <file> <seconds>\n"
	    "  jftest socket inet|local\n"
	    "  jftest unix-serve stream|dgram <path>\n"
	    "  jftest unix-connect stream|dgram <path>\n"
	    "  jftest unix-request <path>\n"
	    "  jftest access exists|read|exec <path>\n"
	    "  jftest realpath <path>\n"
	    "  jftest pty-run <cmd> [args...]\n"
	    "  jftest tty-inject <line>\n"
	    "  jftest rename <src> <dst>\n"
	    "  jftest link <src> <dst>\n"
	    "  jftest enter <pids_file> <cmd> [args...]\n"
	    "  jftest enter-as <uid> <gid> <pids_file> <cmd> [args...]\n"
	    "  jftest exec-enter <exec_file> <cmd> [args...]\n"
	    "  jftest exec-enter-as <uid> <gid> <exec_file> <cmd> [args...]\n"
	    "  jftest try-exec <cmd>\n"
	    "  jftest suid-check\n"
	    "  jftest shared-zero <pids_file>\n"
	    "  jftest delayed-close <target_pids> <payload> <move_pids>\n"
	    "  jftest exec-fail-keep <exec_file> <bad_cmd> <good_cmd> [args...]\n"
	    "  jftest exec-passed-fd <exec_file>\n"
	    "  jftest exec-self-nonet <exec_file> <cmd> [args...]\n"
	    "  jftest probe-worker <nthreads> <self_cap>\n"
	    "  jftest rfork-hold\n"
	    "  jftest exec-dirfd <exec_file> <cloexec:0|1> <cmd> [args...]\n"
	    "  jftest exec-fexec <exec_file> <bin_path>\n"
	    "  jftest jail-zombie <exec_file> <ns_dir> <jid> <cmd>\n"
	    "  jftest bind <inet|inet6> <ip>\n"
	    "  jftest jail-call <v0|v1> <root> <host> <ip|none> <cmd> [args...]\n"
	    "  jftest jail-attach <jid> <cmd> [args...]\n"
	    "  jftest run-as <uid> <gid> <cmd> [args...]\n"
	    "  jftest sysv <shm|sem|msg>\n"
	    "  jftest sysv-mk <shm|sem|msg>\n"
	    "  jftest sysv-op <shmat|shmctl|semop|semctl|msgsnd|msgrcv|msgctl|rmshm|rmsem|rmmsg> <id>\n"
	    "  jftest mqueue <name>\n"
	    "  jftest mqueue-op <create|open|unlink> <name>\n"
	    "  jftest shm-open <name>\n"
	    "  jftest varsym <sys|prison|user|proc> <name> <val>\n"
	    "  jftest proc-probe <op> <pid>\n"
	    "  jftest sigio-wait <readyfile> <hitfile>\n"
	    "  jftest ppid\n"
	    "  jftest readlink <path>\n"
	    "  jftest reap-status\n"
	    "  jftest reap-release\n"
	    "  jftest reap-acquire <cmd> [args...]\n"
	    "  jftest reap-acquire-exec <exec_file> <cmd> [args...]\n"
	    "  jftest init-reap <readyfile> <reapedfile> <stopfile>\n"
	    "  jftest init-contend <rolefile> <stopfile>\n"
	    "  jftest reap-fork-exec <exec_file> <cmd> [args...]\n"
	    "  jftest parent-join-ebusy <exec_file> <readyfile> <stopfile>\n"
	    "  jftest orphan-spawn <infofile> <expect_ppid> <exit_code>\n");
	exit(2);
}

static int
write_all(int fd, const char *buf, size_t len)
{
	ssize_t n;
	size_t off = 0;

	if (len == 0)
		return (write(fd, buf, 0) < 0 ? -1 : 0);
	while (off < len) {
		n = write(fd, buf + off, len - off);
		if (n < 0)
			return (-1);
		off += (size_t)n;
	}
	return (0);
}

static int
file_contains_line(const char *path, const char *needle)
{
	FILE *fp;
	char line[256];
	size_t nlen;
	int found = 0;

	fp = fopen(path, "r");
	if (fp == NULL)
		err(1, "fopen %s", path);
	nlen = strlen(needle);
	while (fgets(line, sizeof(line), fp) != NULL) {
		size_t len = strlen(line);
		while (len > 0 && (line[len - 1] == '\n' ||
		    line[len - 1] == '\r'))
			line[--len] = '\0';
		if (len == nlen && strcmp(line, needle) == 0) {
			found = 1;
			break;
		}
	}
	fclose(fp);
	return (found);
}

static int
cmd_write(const char *path, const char *text, int extra_flags)
{
	int fd;

	fd = open(path, O_WRONLY | extra_flags);
	if (fd < 0)
		err(1, "open %s", path);
	if (write_all(fd, text, strlen(text)) < 0) {
		int saved = errno;
		close(fd);
		errno = saved;
		err(1, "write %s", path);
	}
	if (close(fd) < 0)
		err(1, "close %s", path);
	return (0);
}

static int
cmd_open_close(const char *path)
{
	int fd;

	fd = open(path, O_WRONLY);
	if (fd < 0)
		err(1, "open %s", path);
	if (close(fd) < 0)
		err(1, "close %s", path);
	return (0);
}

static int
cmd_split_commit(const char *path, const char *pidstr, const char *checkpath)
{
	char payload[64];
	size_t len, half;
	int fd;

	snprintf(payload, sizeof(payload), "%s\n", pidstr);
	len = strlen(payload);
	half = len / 2;
	if (half == 0)
		half = 1;
	fd = open(path, O_WRONLY);
	if (fd < 0)
		err(1, "open %s", path);
	if (write_all(fd, payload, half) < 0)
		err(1, "write part 1");
	if (file_contains_line(checkpath, pidstr))
		errx(1, "committed prematurely after first write");
	if (write_all(fd, payload + half, len - half) < 0)
		err(1, "write part 2");
	if (file_contains_line(checkpath, pidstr))
		errx(1, "committed prematurely before close");
	if (close(fd) < 0)
		err(1, "close %s", path);
	if (!file_contains_line(checkpath, pidstr))
		errx(1, "pid %s not present after close", pidstr);
	return (0);
}

static size_t
read_by_one(int fd, char *buf, size_t cap)
{
	ssize_t n;
	size_t total = 0;

	while (total + 1 < cap) {
		n = read(fd, buf + total, 1);
		if (n < 0)
			err(1, "read");
		if (n == 0)
			break;
		total += (size_t)n;
	}
	buf[total] = '\0';
	return (total);
}

static int
cmd_read_reload(const char *path, const char *pidstr, const char *target)
{
	char before[4096], after[4096], payload[64];
	int fd;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		err(1, "open %s", path);
	read_by_one(fd, before, sizeof(before));
	if (strstr(before, pidstr) != NULL)
		errx(1, "pid %s unexpectedly present before migration", pidstr);
	snprintf(payload, sizeof(payload), "%s\n", pidstr);
	cmd_write(target, payload, 0);
	if (lseek(fd, 0, SEEK_SET) != 0)
		err(1, "lseek");
	read_by_one(fd, after, sizeof(after));
	close(fd);
	if (strstr(after, pidstr) == NULL)
		errx(1, "pid %s not observed after lseek(0) reload", pidstr);
	return (0);
}

static void
wait_kqueue(int fd, int seconds)
{
	struct kevent change, event;
	struct timespec timeout;
	int kq, n;

	kq = kqueue();
	if (kq < 0)
		err(1, "kqueue");
	EV_SET(&change, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR,
	    NOTE_WRITE | NOTE_DELETE, 0, NULL);
	if (kevent(kq, &change, 1, NULL, 0, NULL) < 0)
		err(1, "kevent register");
	fprintf(stderr, "ready\n");
	fflush(stderr);
	timeout.tv_sec = seconds;
	timeout.tv_nsec = 0;
	n = kevent(kq, NULL, 0, &event, 1, &timeout);
	if (n < 0)
		err(1, "kevent wait");
	if (n == 0)
		printf("timeout\n");
	else if (event.fflags & NOTE_DELETE)
		printf("delete\n");
	else if (event.fflags & NOTE_WRITE)
		printf("write\n");
	else
		printf("fflags %#x\n", event.fflags);
}

static void
wait_poll(int fd, int seconds)
{
	struct pollfd pfd;
	int n;

	pfd.fd = fd;
	pfd.events = POLLPRI;
	pfd.revents = 0;
	fprintf(stderr, "ready\n");
	fflush(stderr);
	n = poll(&pfd, 1, seconds * 1000);
	if (n < 0)
		err(1, "poll");
	if (n == 0)
		printf("timeout\n");
	else if (pfd.revents & POLLPRI)
		printf("pri\n");
	else
		printf("revents %#x\n", pfd.revents);
}

static int
cmd_wait(const char *mode, const char *path, const char *secstr)
{
	char *end;
	long seconds;
	int fd;

	seconds = strtol(secstr, &end, 10);
	if (*secstr == '\0' || *end != '\0' || seconds < 0 || seconds > 3600)
		usage();
	fd = open(path, O_RDONLY);
	if (fd < 0)
		err(1, "open %s", path);
	if (strcmp(mode, "kqueue") == 0)
		wait_kqueue(fd, (int)seconds);
	else if (strcmp(mode, "poll") == 0)
		wait_poll(fd, (int)seconds);
	else
		usage();
	close(fd);
	return (0);
}

static int
cmd_write_hold(const char *path, const char *data)
{
	char ch;
	int fd;

	fd = open(path, O_WRONLY | O_TRUNC);
	if (fd < 0)
		err(1, "open %s", path);
	if (write_all(fd, data, strlen(data)) < 0)
		err(1, "write %s", path);
	fprintf(stderr, "ready\n");
	fflush(stderr);
	while (read(STDIN_FILENO, &ch, 1) > 0)
		continue;
	if (close(fd) < 0)
		err(1, "close %s", path);
	return (0);
}

static int
cmd_socket(const char *kind)
{
	int domain, fd;

	if (strcmp(kind, "inet") == 0)
		domain = AF_INET;
	else if (strcmp(kind, "local") == 0)
		domain = AF_LOCAL;
	else
		usage();
	fd = socket(domain, SOCK_STREAM, 0);
	if (fd < 0)
		err(1, "socket %s", kind);
	close(fd);
	return (0);
}

static int
unix_socket(const char *kind, const char *path, struct sockaddr_un *sun)
{
	int fd, type;

	if (strcmp(kind, "stream") == 0)
		type = SOCK_STREAM;
	else if (strcmp(kind, "dgram") == 0)
		type = SOCK_DGRAM;
	else
		usage();
	memset(sun, 0, sizeof(*sun));
	sun->sun_family = AF_UNIX;
	if (strlcpy(sun->sun_path, path, sizeof(sun->sun_path)) >=
	    sizeof(sun->sun_path))
		errx(2, "socket path too long: %s", path);
	sun->sun_len = SUN_LEN(sun);
	fd = socket(AF_UNIX, type, 0);
	if (fd < 0)
		err(1, "socket %s", kind);
	return (fd);
}

/* Holds a bound socket open until killed. */
static int
cmd_unix_serve(const char *kind, const char *path)
{
	struct sockaddr_un sun;
	int fd;

	fd = unix_socket(kind, path, &sun);
	if (bind(fd, (struct sockaddr *)&sun, sun.sun_len) < 0)
		err(1, "bind %s", path);
	if (strcmp(kind, "stream") == 0 && listen(fd, 16) < 0)
		err(1, "listen %s", path);
	fprintf(stderr, "ready\n");
	for (;;)
		pause();
}

static int
cmd_unix_connect(const char *kind, const char *path)
{
	struct sockaddr_un sun;
	int fd;

	fd = unix_socket(kind, path, &sun);
	if (strcmp(kind, "stream") == 0) {
		if (connect(fd, (struct sockaddr *)&sun, sun.sun_len) < 0)
			err(1, "connect %s", path);
	} else if (sendto(fd, "x", 1, 0, (struct sockaddr *)&sun,
	    sun.sun_len) < 0) {
		err(1, "sendto %s", path);
	}
	close(fd);
	return (0);
}

static void
copy_all(int from, int to)
{
	char buf[4096];
	ssize_t n;

	while ((n = read(from, buf, sizeof(buf))) > 0) {
		if (write_all(to, buf, (size_t)n) < 0) {
			/* The reply of a peer that hung up can still be read. */
			if (errno == EPIPE)
				return;
			err(1, "write");
		}
	}
	if (n < 0)
		err(1, "read");
}

/* Sends stdin to a stream socket, then copies the reply to stdout. */
static int
cmd_unix_request(const char *path)
{
	struct sockaddr_un sun;
	int fd;

	fd = unix_socket("stream", path, &sun);
	if (connect(fd, (struct sockaddr *)&sun, sun.sun_len) < 0)
		err(1, "connect %s", path);
	signal(SIGPIPE, SIG_IGN);
	copy_all(STDIN_FILENO, fd);
	if (shutdown(fd, SHUT_WR) < 0 && errno != ENOTCONN && errno != EPIPE)
		err(1, "shutdown");
	copy_all(fd, STDOUT_FILENO);
	close(fd);
	return (0);
}

static int
cmd_access(const char *kind, const char *path)
{
	int mode;

	if (strcmp(kind, "exists") == 0)
		mode = F_OK;
	else if (strcmp(kind, "read") == 0)
		mode = R_OK;
	else if (strcmp(kind, "exec") == 0)
		mode = X_OK;
	else
		usage();
	if (access(path, mode) < 0)
		err(1, "access %s", path);
	return (0);
}

static int
cmd_realpath(const char *path)
{
	char resolved[PATH_MAX];

	if (realpath(path, resolved) == NULL)
		err(1, "realpath %s", path);
	puts(resolved);
	return (0);
}

/*
 * Runs a command as the leader of a new session on its own terminal and
 * copies the terminal output to stdout.
 */
static int
cmd_pty_run(char **argv)
{
	char buf[1024], *name;
	ssize_t n;
	pid_t pid;
	int master, slave, status;

	master = posix_openpt(O_RDWR | O_NOCTTY);
	if (master < 0 || grantpt(master) < 0 || unlockpt(master) < 0 ||
	    (name = ptsname(master)) == NULL)
		err(1, "openpt");
	pid = fork();
	if (pid < 0)
		err(1, "fork");
	if (pid == 0) {
		if (setsid() < 0)
			err(1, "setsid");
		slave = open(name, O_RDWR);
		if (slave < 0)
			err(1, "open %s", name);
		if (ioctl(slave, TIOCSCTTY, NULL) < 0)
			err(1, "TIOCSCTTY");
		close(master);
		if (dup2(slave, 0) < 0 || dup2(slave, 1) < 0 ||
		    dup2(slave, 2) < 0)
			err(1, "dup2");
		if (slave > 2)
			close(slave);
		execv(argv[0], argv);
		err(1, "execv %s", argv[0]);
	}
	while ((n = read(master, buf, sizeof(buf))) > 0) {
		if (write_all(STDOUT_FILENO, buf, (size_t)n) < 0)
			err(1, "write");
	}
	if (waitpid(pid, &status, 0) < 0)
		err(1, "waitpid");
	close(master);
	return (WIFEXITED(status) ? WEXITSTATUS(status) : 1);
}

/* Types a line into the terminal on stdin. */
static int
cmd_tty_inject(const char *line)
{
	const char *p;

	for (p = line; *p != '\0'; ++p) {
		if (ioctl(STDIN_FILENO, TIOCSTI, p) < 0)
			err(1, "TIOCSTI");
	}
	if (ioctl(STDIN_FILENO, TIOCSTI, "\n") < 0)
		err(1, "TIOCSTI");
	return (0);
}

static int
cmd_rename(const char *src, const char *dst)
{
	if (rename(src, dst) < 0)
		err(1, "rename %s %s", src, dst);
	return (0);
}

static int
cmd_link(const char *src, const char *dst)
{
	if (link(src, dst) < 0)
		err(1, "link %s %s", src, dst);
	return (0);
}

static int
cmd_enter_payload(const char *path, const char *payload, char **argv)
{
	int fd;

	fd = open(path, O_WRONLY | O_TRUNC);
	if (fd < 0)
		err(1, "open %s", path);
	if (write_all(fd, payload, strlen(payload)) < 0)
		err(1, "write %s", path);
	if (close(fd) < 0)
		err(1, "close %s", path);
	execv(argv[0], argv);
	err(1, "execv %s", argv[0]);
}

static unsigned long
parse_ulong(const char *s, const char *what)
{
	char *end;
	unsigned long val;

	if (*s == '\0')
		errx(2, "invalid %s: %s", what, s);
	errno = 0;
	val = strtoul(s, &end, 10);
	if (errno != 0 || *end != '\0')
		errx(2, "invalid %s: %s", what, s);
	return (val);
}

static int
cmd_enter_as_payload(const char *uidstr, const char *gidstr, const char *path,
    const char *payload, char **argv)
{
	uid_t uid;
	gid_t gid;
	int fd;

	uid = (uid_t)parse_ulong(uidstr, "uid");
	gid = (gid_t)parse_ulong(gidstr, "gid");
	fd = open(path, O_WRONLY | O_TRUNC);
	if (fd < 0)
		err(1, "open %s", path);
	if (write_all(fd, payload, strlen(payload)) < 0)
		err(1, "write %s", path);
	if (close(fd) < 0)
		err(1, "close %s", path);
	if (setgroups(1, &gid) < 0)
		err(1, "setgroups");
	if (setgid(gid) < 0)
		err(1, "setgid");
	if (setuid(uid) < 0)
		err(1, "setuid");
	execv(argv[0], argv);
	err(1, "execv %s", argv[0]);
}

static int
cmd_try_exec(const char *cmd)
{
	printf("entered-noexec\n");
	fflush(stdout);
	execl(cmd, cmd, (char *)NULL);
	err(1, "execl %s", cmd);
}

static int
cmd_suid_check(void)
{
	printf("euid=%u ruid=%u egid=%u rgid=%u\n",
	    (unsigned)geteuid(), (unsigned)getuid(),
	    (unsigned)getegid(), (unsigned)getgid());
	return (0);
}

static int
cmd_shared_zero(const char *path)
{
	pid_t pid;
	int fd, status;

	fd = open(path, O_WRONLY | O_TRUNC);
	if (fd < 0)
		err(1, "open %s", path);
	if (write_all(fd, "0", 1) < 0)
		err(1, "write part 1");
	pid = fork();
	if (pid < 0)
		err(1, "fork");
	if (pid == 0) {
		if (write_all(fd, "\n", 1) < 0)
			_exit(1);
		_exit(0);
	}
	if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) ||
	    WEXITSTATUS(status) != 0)
		errx(1, "child write failed");
	if (close(fd) < 0)
		err(1, "close %s", path);
	return (0);
}

static int
cmd_delayed_close(const char *target, const char *payload, const char *move)
{
	int fd;

	fd = open(target, O_WRONLY | O_TRUNC);
	if (fd < 0)
		err(1, "open %s", target);
	if (write_all(fd, payload, strlen(payload)) < 0)
		err(1, "write %s", target);
	cmd_write(move, "0\n", O_TRUNC);
	if (close(fd) < 0)
		err(1, "close %s", target);
	return (0);
}

static int
read_small(const char *path, char *buf, size_t cap)
{
	ssize_t n;
	int fd;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		err(1, "open %s", path);
	n = read(fd, buf, cap - 1);
	if (n < 0)
		err(1, "read %s", path);
	buf[n] = '\0';
	close(fd);
	return (0);
}

static int
cmd_exec_fail_keep(const char *exec_path, const char *bad_cmd, char **argv)
{
	char buf[16];
	pid_t pid;
	int status;

	cmd_write(exec_path, "1\n", O_TRUNC);
	read_small(exec_path, buf, sizeof(buf));
	if (strcmp(buf, "1\n") != 0)
		errx(1, "expected armed 1, got '%s'", buf);
	pid = fork();
	if (pid < 0)
		err(1, "fork");
	if (pid == 0) {
		read_small(exec_path, buf, sizeof(buf));
		_exit(strcmp(buf, "0\n") == 0 ? 0 : 1);
	}
	if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) ||
	    WEXITSTATUS(status) != 0)
		errx(1, "child unexpectedly inherited armed jail.exec");
	if (execl(bad_cmd, bad_cmd, (char *)NULL) == 0)
		errx(1, "bad_cmd unexpectedly succeeded");
	read_small(exec_path, buf, sizeof(buf));
	if (strcmp(buf, "1\n") != 0)
		errx(1, "armed target lost after failed execve: '%s'", buf);
	execv(argv[0], argv);
	err(1, "execv %s", argv[0]);
}

static int
cmd_exec_passed_fd(const char *exec_path)
{
	char ch;
	pid_t pid;
	int fd, pfd[2], status;

	if (pipe(pfd) < 0)
		err(1, "pipe");
	fd = open(exec_path, O_WRONLY | O_TRUNC);
	if (fd < 0)
		err(1, "open %s", exec_path);
	if (write_all(fd, "1\n", 2) < 0)
		err(1, "write %s", exec_path);
	pid = fork();
	if (pid < 0)
		err(1, "fork");
	if (pid == 0) {
		close(pfd[1]);
		while (read(pfd[0], &ch, 1) > 0)
			continue;
		close(pfd[0]);
		if (close(fd) == 0)
			_exit(0);
		_exit(errno);
	}
	close(pfd[0]);
	close(fd);
	close(pfd[1]);
	if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status))
		errx(1, "waitpid failed");
	if (WEXITSTATUS(status) != EPERM)
		errx(1, "expected EPERM (%d), got %d", EPERM,
		    WEXITSTATUS(status));
	return (0);
}

static int
cmd_exec_self_nonet(const char *exec_path, char **argv)
{
	if (syscap_set(SYSCAP_NONET, __SYSCAP_ALL, NULL, 0) < 0)
		err(1, "syscap_set");
	return (cmd_enter_payload(exec_path, "1\n", argv));
}

struct worker_ctx {
	int req_fd;
	int rep_fd;
};

static int
read_line_fd(int fd, char *buf, size_t cap)
{
	size_t len = 0;
	ssize_t n = 0;
	char ch;

	if (cap == 0)
		return (-1);
	while (len + 1 < cap) {
		n = read(fd, &ch, 1);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return (-1);
		}
		if (n == 0)
			break;
		if (ch == '\n')
			break;
		if (ch != '\r')
			buf[len++] = ch;
	}
	buf[len] = '\0';
	return (len == 0 && n == 0 ? 0 : 1);
}

static size_t
format_uint(char *buf, size_t cap, unsigned long val)
{
	char rev[32];
	size_t i = 0, j = 0;

	do {
		rev[j++] = (char)('0' + (val % 10));
		val /= 10;
	} while (val > 0 && j < sizeof(rev));
	while (j > 0 && i + 1 < cap)
		buf[i++] = rev[--j];
	buf[i] = '\0';
	return (i);
}

static void
format_reply(char *buf, size_t cap, int errnum)
{
	size_t n;

	if (errnum == 0) {
		if (cap >= 4)
			memcpy(buf, "ok\n", 4);
		return;
	}
	if (cap < 8)
		return;
	memcpy(buf, "err ", 4);
	n = format_uint(buf + 4, cap - 5,
	    (unsigned long)(errnum > 0 ? errnum : EIO));
	buf[4 + n] = '\n';
	buf[5 + n] = '\0';
}

static int
probe_socket(int domain)
{
	int fd;

	fd = socket(domain, SOCK_STREAM, 0);
	if (fd < 0)
		return (errno);
	close(fd);
	return (0);
}

static int
probe_read_file(const char *path)
{
	char ch;
	ssize_t n;
	int fd, saved;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return (errno);
	n = read(fd, &ch, 1);
	saved = (n < 0) ? errno : 0;
	close(fd);
	return (saved);
}

static int
probe_fork_inet(void)
{
	pid_t pid;
	int fd, status;

	pid = fork();
	if (pid < 0)
		return (errno);
	if (pid == 0) {
		fd = socket(AF_INET, SOCK_STREAM, 0);
		if (fd < 0)
			_exit(errno);
		close(fd);
		_exit(0);
	}
	if (waitpid(pid, &status, 0) < 0)
		return (errno);
	if (WIFEXITED(status))
		return (WEXITSTATUS(status));
	return (EIO);
}

static int
probe_fork_exec(void)
{
	pid_t pid;
	int status;

	pid = fork();
	if (pid < 0)
		return (errno);
	if (pid == 0) {
		execl("/usr/bin/true", "true", (char *)NULL);
		_exit(errno);
	}
	if (waitpid(pid, &status, 0) < 0)
		return (errno);
	if (WIFEXITED(status))
		return (WEXITSTATUS(status));
	return (EIO);
}

static int
probe_fork_child(const char *pidfile)
{
	char buf[32], ch;
	size_t n;
	pid_t pid;
	int pfd[2], fd;

	if (pipe(pfd) < 0)
		return (errno);
	pid = fork();
	if (pid < 0) {
		int saved = errno;
		close(pfd[0]);
		close(pfd[1]);
		return (saved);
	}
	if (pid == 0) {
		close(pfd[0]);
		fd = open(pidfile, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd >= 0) {
			n = format_uint(buf, sizeof(buf) - 1,
			    (unsigned long)getpid());
			buf[n++] = '\n';
			(void)write_all(fd, buf, n);
			close(fd);
		}
		close(pfd[1]);
		for (;;)
			sleep(60);
		_exit(0);
	}
	close(pfd[1]);
	while (read(pfd[0], &ch, 1) > 0)
		continue;
	close(pfd[0]);
	return (0);
}

static void
worker_lwp_entry(void *arg)
{
	struct worker_ctx *ctx = (struct worker_ctx *)arg;
	char line[1024], reply[64];
	int errnum = 0;

	if (write_all(ctx->rep_fd, "ready\n", 6) < 0)
		extexit(EXTEXIT_LWP, 1, NULL);
	while (read_line_fd(ctx->req_fd, line, sizeof(line)) > 0) {
		if (strcmp(line, "quit") == 0) {
			(void)write_all(ctx->rep_fd, "ok\n", 3);
			extexit(EXTEXIT_LWP, 0, NULL);
			break;
		} else if (strcmp(line, "inet") == 0) {
			errnum = probe_socket(AF_INET);
		} else if (strcmp(line, "local") == 0) {
			errnum = probe_socket(AF_LOCAL);
		} else if (strncmp(line, "read ", 5) == 0) {
			errnum = probe_read_file(line + 5);
		} else if (strcmp(line, "fork-inet") == 0) {
			errnum = probe_fork_inet();
		} else {
			errnum = EINVAL;
		}
		format_reply(reply, sizeof(reply), errnum);
		if (write_all(ctx->rep_fd, reply, strlen(reply)) < 0)
			break;
	}
	extexit(EXTEXIT_LWP, 0, NULL);
}

static int
cmd_probe_worker(const char *nthrstr, const char *self_cap)
{
	struct lwp_params params;
	struct worker_ctx wctx;
	char line[1024], reply[64];
	void *stack = NULL;
	size_t stacksz = 65536;
	unsigned long nthreads;
	lwpid_t wtid = 0;
	int req_pipe[2] = { -1, -1 };
	int rep_pipe[2] = { -1, -1 };
	int errnum = 0;

	nthreads = parse_ulong(nthrstr, "nthreads");
	if (nthreads != 1 && nthreads != 2)
		errx(2, "nthreads must be 1 or 2");
	if (strcmp(self_cap, "nonet") == 0) {
		if (syscap_set(SYSCAP_NONET, __SYSCAP_ALL, NULL, 0) < 0)
			err(1, "syscap_set");
	} else if (strcmp(self_cap, "none") != 0) {
		errx(2, "unknown self_cap: %s", self_cap);
	}

	if (nthreads > 1) {
		if (pipe(req_pipe) < 0 || pipe(rep_pipe) < 0)
			err(1, "pipe");
		stack = mmap(NULL, stacksz, PROT_READ | PROT_WRITE,
		    MAP_ANON | MAP_PRIVATE, -1, 0);
		if (stack == MAP_FAILED)
			err(1, "mmap");
		wctx.req_fd = req_pipe[0];
		wctx.rep_fd = rep_pipe[1];
		memset(&params, 0, sizeof(params));
		params.lwp_func = worker_lwp_entry;
		params.lwp_arg = &wctx;
		params.lwp_stack = (char *)stack + stacksz;
		params.lwp_tid1 = &wtid;
		if (lwp_create(&params) < 0)
			err(1, "lwp_create");
		if (read_line_fd(rep_pipe[0], reply, sizeof(reply)) <= 0 ||
		    strcmp(reply, "ready") != 0)
			errx(1, "worker LWP failed to start");
	}

	fprintf(stderr, "ready\n");
	fflush(stderr);

	while (fgets(line, sizeof(line), stdin) != NULL) {
		size_t len = strlen(line);

		while (len > 0 && (line[len - 1] == '\n' ||
		    line[len - 1] == '\r'))
			line[--len] = '\0';
		if (strcmp(line, "quit") == 0) {
			if (nthreads > 1) {
				if (write_all(req_pipe[1], "quit\n", 5) == 0)
					(void)read_line_fd(rep_pipe[0], reply,
					    sizeof(reply));
			}
			printf("ok\n");
			fflush(stdout);
			break;
		} else if (strncmp(line, "w-", 2) == 0) {
			if (nthreads <= 1) {
				format_reply(reply, sizeof(reply), EINVAL);
			} else {
				const char *sub = line + 2;
				size_t slen = strlen(sub);

				if (write_all(req_pipe[1], sub, slen) < 0 ||
				    write_all(req_pipe[1], "\n", 1) < 0 ||
				    read_line_fd(rep_pipe[0], reply,
				    sizeof(reply) - 1) <= 0)
					err(1, "worker ipc");
				strcat(reply, "\n");
			}
			printf("%s", reply);
			fflush(stdout);
			continue;
		} else if (strcmp(line, "inet") == 0) {
			errnum = probe_socket(AF_INET);
		} else if (strcmp(line, "local") == 0) {
			errnum = probe_socket(AF_LOCAL);
		} else if (strncmp(line, "read ", 5) == 0) {
			errnum = probe_read_file(line + 5);
		} else if (strcmp(line, "fork-exec") == 0) {
			errnum = probe_fork_exec();
		} else if (strncmp(line, "fork-child ", 11) == 0) {
			errnum = probe_fork_child(line + 11);
		} else {
			errnum = EINVAL;
		}
		format_reply(reply, sizeof(reply), errnum);
		printf("%s", reply);
		fflush(stdout);
	}

	if (nthreads > 1) {
		close(req_pipe[1]);
		while (wtid > 0 && lwp_kill(-1, wtid, 0) == 0)
			usleep(1000);
		close(req_pipe[0]);
		close(rep_pipe[0]);
		close(rep_pipe[1]);
		munmap(stack, stacksz);
	}
	return (0);
}

static int
cmd_rfork_hold(void)
{
	pid_t pid;
	char ch;
	int status;

	pid = rfork(RFPROC);
	if (pid < 0)
		err(1, "rfork");
	if (pid == 0) {
		for (;;)
			sleep(60);
		_exit(0);
	}
	fprintf(stderr, "ready %d\n", (int)pid);
	fflush(stderr);
	while (read(STDIN_FILENO, &ch, 1) > 0)
		continue;
	kill(pid, SIGKILL);
	waitpid(pid, &status, 0);
	return (0);
}

static int
cmd_exec_dirfd(const char *exec_path, const char *clo, char **argv)
{
	int dfd, flags = O_RDONLY | O_DIRECTORY;

	if (strcmp(clo, "1") == 0)
		flags |= O_CLOEXEC;
	else if (strcmp(clo, "0") != 0)
		usage();
	dfd = open("/tmp", flags);
	if (dfd < 0)
		err(1, "open /tmp");
	cmd_write(exec_path, "1\n", O_TRUNC);
	execv(argv[0], argv);
	err(1, "execv %s", argv[0]);
}

static int
cmd_exec_fexec(const char *exec_path, const char *bin_path)
{
	char *argv[2];
	char *envp[1] = { NULL };
	int fd;

	fd = open(bin_path, O_RDONLY);
	if (fd < 0)
		err(1, "open %s", bin_path);
	cmd_write(exec_path, "1\n", O_TRUNC);
	argv[0] = (char *)(uintptr_t)bin_path;
	argv[1] = NULL;
	fexecve(fd, argv, envp);
	err(1, "fexecve %s", bin_path);
}

static int
cmd_jail_zombie(const char *exec_path, const char *ns_dir, const char *jidstr,
    const char *cmd)
{
	pid_t pid;
	int jid, status, tries;
	char listbuf[4096];
	size_t listlen;

	jid = (int)parse_ulong(jidstr, "jid");
	pid = fork();
	if (pid < 0)
		err(1, "fork");
	if (pid == 0) {
		cmd_write(exec_path, "1\n", O_TRUNC);
		execl(cmd, cmd, (char *)NULL);
		_exit(127);
	}
	for (tries = 0; tries < 60; ++tries) {
		if (access(ns_dir, F_OK) != 0 && errno == ENOENT)
			break;
		usleep(50000);
	}
	if (access(ns_dir, F_OK) == 0) {
		waitpid(pid, &status, 0);
		errx(1, "transient jail dir %s still exists while zombie unreaped",
		    ns_dir);
	}
	if (jail_attach(jid) == 0)
		errx(1, "jail_attach(%d) unexpectedly succeeded on evicted transient jail",
		    jid);
	listlen = sizeof(listbuf) - 1;
	if (sysctlbyname("jail.list", listbuf, &listlen, NULL, 0) == 0) {
		char needle[32], *p = listbuf;
		listbuf[listlen] = '\0';
		snprintf(needle, sizeof(needle), "%d ", jid);
		while (p != NULL) {
			if (strncmp(p, needle, strlen(needle)) == 0) {
				waitpid(pid, &status, 0);
				errx(1, "evicted jid %d still in jail.list", jid);
			}
			p = strchr(p, '\n');
			if (p != NULL)
				++p;
		}
	}
	if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) ||
	    WEXITSTATUS(status) != 0)
		errx(1, "transient jail child failed (status=%d)", status);
	return (0);
}

static socklen_t
fill_sockaddr(const char *ipstr, struct sockaddr_storage *ss)
{
	memset(ss, 0, sizeof(*ss));
	if (strchr(ipstr, ':') != NULL) {
		struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)ss;
		s6->sin6_len = sizeof(*s6);
		s6->sin6_family = AF_INET6;
		if (inet_pton(AF_INET6, ipstr, &s6->sin6_addr) != 1)
			errx(2, "bad ipv6: %s", ipstr);
		return (sizeof(*s6));
	} else {
		struct sockaddr_in *s4 = (struct sockaddr_in *)ss;
		s4->sin_len = sizeof(*s4);
		s4->sin_family = AF_INET;
		if (inet_pton(AF_INET, ipstr, &s4->sin_addr) != 1)
			errx(2, "bad ipv4: %s", ipstr);
		return (sizeof(*s4));
	}
}

static int
cmd_bind(const char *fam, const char *ipstr)
{
	struct sockaddr_storage ss;
	socklen_t slen = fill_sockaddr(ipstr, &ss);
	int af = strcmp(fam, "inet") == 0 ? AF_INET :
	    strcmp(fam, "inet6") == 0 ? AF_INET6 : -1;
	int fd;

	if (af < 0 || ss.ss_family != af)
		usage();
	fd = socket(af, SOCK_STREAM, 0);
	if (fd < 0)
		err(1, "socket %s", fam);
	if (bind(fd, (struct sockaddr *)&ss, slen) < 0) {
		int saved = errno;
		close(fd);
		errno = saved;
		err(1, "bind %s", ipstr);
	}
	close(fd);
	return (0);
}

static int
cmd_jail_call(const char *ver, const char *root, const char *host,
    const char *ipstr, char **argv)
{
	struct sockaddr_storage ips[4];
	char cwd[MAXPATHLEN];
	int jid;

	if (chdir("/etc") < 0)
		err(1, "chdir /etc");
	if (strcmp(ver, "v0") == 0) {
		struct jail_v0 j0;
		struct in_addr in;

		if (inet_pton(AF_INET, ipstr, &in) != 1)
			errx(2, "bad ipv4: %s", ipstr);
		j0.version = 0;
		j0.path = (char *)(uintptr_t)root;
		j0.hostname = (char *)(uintptr_t)host;
		j0.ip_number = ntohl(in.s_addr);
		jid = jail((struct jail *)&j0);
	} else if (strcmp(ver, "v1") == 0) {
		struct jail j1;
		u_int nips = 0;

		memset(&j1, 0, sizeof(j1));
		j1.version = 1;
		j1.path = (char *)(uintptr_t)root;
		j1.hostname = (char *)(uintptr_t)host;
		if (strcmp(ipstr, "none") != 0) {
			const char *p = ipstr, *c;
			char tok[64];

			while (*p != '\0') {
				size_t len;

				if (nips >= 4)
					errx(2, "too many ips");
				c = strchr(p, ',');
				len = c != NULL ? (size_t)(c - p) : strlen(p);
				if (len == 0 || len >= sizeof(tok))
					errx(2, "bad ip token");
				memcpy(tok, p, len);
				tok[len] = '\0';
				(void)fill_sockaddr(tok, &ips[nips++]);
				p = c != NULL ? c + 1 : p + len;
			}
			j1.n_ips = nips;
			j1.ips = ips;
		}
		jid = jail(&j1);
	} else {
		usage();
	}
	if (jid < 0)
		err(1, "jail");
	if (getcwd(cwd, sizeof(cwd)) == NULL || strcmp(cwd, "/") != 0)
		errx(1, "jail did not switch cwd to / (got '%s')", cwd);
	if (access("marker", R_OK) != 0)
		err(1, "relative marker lookup after jail failed");
	execv(argv[0], argv);
	err(1, "execv %s", argv[0]);
}

static int
cmd_jail_list_nul(void)
{
	char *buf;
	size_t len = 0;

	if (sysctlbyname("jail.list", NULL, &len, NULL, 0) < 0)
		err(1, "sysctlbyname jail.list size");
	if (len == 0)
		errx(1, "jail.list unexpectedly empty");
	buf = malloc(len);
	if (buf == NULL)
		err(1, "malloc");
	memset(buf, 0x5a, len);
	if (sysctlbyname("jail.list", buf, &len, NULL, 0) < 0)
		err(1, "sysctlbyname jail.list");
	if (len == 0 || buf[len - 1] != '\0')
		errx(1, "jail.list not NUL-terminated (len=%zu, last=0x%02x)",
		    len, len > 0 ? (unsigned char)buf[len - 1] : 0);
	free(buf);
	return (0);
}

static int
cmd_jail_manyip(const char *root, const char *countstr, char **argv)
{
	struct sockaddr_storage *ips;
	struct jail j1;
	u_int nips, i;
	int jid;

	nips = (u_int)parse_ulong(countstr, "count");
	ips = calloc(nips, sizeof(*ips));
	if (ips == NULL)
		err(1, "calloc");
	for (i = 0; i < nips; ++i) {
		struct sockaddr_in *s4 = (struct sockaddr_in *)&ips[i];

		s4->sin_len = sizeof(*s4);
		s4->sin_family = AF_INET;
		s4->sin_addr.s_addr = htonl(0x0a000001U + i);
	}
	memset(&j1, 0, sizeof(j1));
	j1.version = 1;
	j1.path = (char *)(uintptr_t)root;
	j1.hostname = (char *)(uintptr_t)"manyip.test";
	j1.n_ips = nips;
	j1.ips = ips;
	jid = jail(&j1);
	free(ips);
	if (jid < 0)
		err(1, "jail manyip");
	execv(argv[0], argv);
	err(1, "execv %s", argv[0]);
}

static int
cmd_jail_dirfd(const char *mode, const char *target, const char *clo)
{
	int dfd, flags = O_RDONLY | O_DIRECTORY;

	if (strcmp(clo, "1") == 0)
		flags |= O_CLOEXEC;
	else if (strcmp(clo, "0") != 0)
		usage();
	dfd = open("/etc", flags);
	if (dfd < 0)
		err(1, "open /etc");
	if (strcmp(mode, "attach") == 0) {
		int jid = (int)parse_ulong(target, "jid");
		if (jail_attach(jid) == 0)
			errx(1, "jail_attach(%d) unexpectedly allowed dirfd",
			    jid);
		err(1, "jail_attach %d", jid);
	} else if (strcmp(mode, "call") == 0) {
		struct jail j1;
		memset(&j1, 0, sizeof(j1));
		j1.version = 1;
		j1.path = (char *)(uintptr_t)target;
		j1.hostname = (char *)(uintptr_t)"dirfd.test";
		if (jail(&j1) >= 0)
			errx(1, "jail() unexpectedly allowed dirfd");
		err(1, "jail");
	}
	usage();
	return (2);
}

static void *
mt_sleep_thread(void *arg)
{
	int fd = *(int *)arg;
	char ch;

	(void)read(fd, &ch, 1);
	return (NULL);
}

static int
cmd_jail_attach_mt(const char *jidstr)
{
	int jid = (int)parse_ulong(jidstr, "jid");
	int pfd[2], rc, saved;
	pthread_t th;

	if (pipe(pfd) < 0)
		err(1, "pipe");
	if ((rc = pthread_create(&th, NULL, mt_sleep_thread, &pfd[0])) != 0)
		errc(1, rc, "pthread_create");
	rc = jail_attach(jid);
	saved = errno;
	close(pfd[1]);
	pthread_join(th, NULL);
	close(pfd[0]);
	if (rc == 0)
		errx(1, "multi-threaded jail_attach(%d) unexpectedly succeeded",
		    jid);
	errno = saved;
	err(1, "jail_attach %d", jid);
}

static int
cmd_jail_attach(const char *jidstr, char **argv)
{
	char cwd[MAXPATHLEN];
	int jid = (int)parse_ulong(jidstr, "jid");

	if (chdir("/etc") < 0)
		err(1, "chdir /etc");
	if (jail_attach(jid) < 0)
		err(1, "jail_attach %d", jid);
	if (getcwd(cwd, sizeof(cwd)) == NULL || strcmp(cwd, "/") != 0)
		errx(1, "jail_attach did not switch cwd to / (got '%s')", cwd);
	if (access("marker", R_OK) != 0)
		err(1, "relative marker lookup after jail_attach failed");
	execv(argv[0], argv);
	err(1, "execv %s", argv[0]);
}

static int
cmd_run_as(const char *uidstr, const char *gidstr, char **argv)
{
	uid_t uid = (uid_t)parse_ulong(uidstr, "uid");
	gid_t gid = (gid_t)parse_ulong(gidstr, "gid");

	if (setgroups(1, &gid) < 0)
		err(1, "setgroups");
	if (setgid(gid) < 0)
		err(1, "setgid");
	if (setuid(uid) < 0)
		err(1, "setuid");
	execv(argv[0], argv);
	err(1, "execv %s", argv[0]);
}

static int
cmd_sysv(const char *kind)
{
	int id;

	if (strcmp(kind, "shm") == 0) {
		id = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600);
		if (id < 0)
			err(1, "shmget");
		if (shmctl(id, IPC_RMID, NULL) < 0)
			err(1, "shmctl IPC_RMID");
		return (0);
	}
	if (strcmp(kind, "sem") == 0) {
		id = semget(IPC_PRIVATE, 1, IPC_CREAT | 0600);
		if (id < 0)
			err(1, "semget");
		if (semctl(id, 0, IPC_RMID) < 0)
			err(1, "semctl IPC_RMID");
		return (0);
	}
	if (strcmp(kind, "msg") == 0) {
		id = msgget(IPC_PRIVATE, IPC_CREAT | 0600);
		if (id < 0)
			err(1, "msgget");
		if (msgctl(id, IPC_RMID, NULL) < 0)
			err(1, "msgctl IPC_RMID");
		return (0);
	}
	usage();
	return (2);
}

static int
cmd_sysv_mk(const char *kind)
{
	int id;

	if (strcmp(kind, "shm") == 0)
		id = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0666);
	else if (strcmp(kind, "sem") == 0)
		id = semget(IPC_PRIVATE, 1, IPC_CREAT | 0666);
	else if (strcmp(kind, "msg") == 0)
		id = msgget(IPC_PRIVATE, IPC_CREAT | 0666);
	else
		usage();
	if (id < 0)
		err(1, "sysv-mk %s", kind);
	printf("%d\n", id);
	return (0);
}

static int
cmd_sysv_op(const char *op, const char *idstr)
{
	int id = (int)parse_ulong(idstr, "id");

	if (strcmp(op, "shmat") == 0) {
		void *p = shmat(id, NULL, 0);
		if (p == (void *)-1)
			err(1, "shmat");
		if (shmdt(p) < 0)
			err(1, "shmdt");
		return (0);
	}
	if (strcmp(op, "shmctl") == 0) {
		struct shmid_ds ds;
		if (shmctl(id, IPC_STAT, &ds) < 0)
			err(1, "shmctl");
		return (0);
	}
	if (strcmp(op, "semop") == 0) {
		struct sembuf sb = { 0, 0, IPC_NOWAIT };
		if (semop(id, &sb, 1) < 0)
			err(1, "semop");
		return (0);
	}
	if (strcmp(op, "semctl") == 0) {
		if (semctl(id, 0, GETVAL) < 0)
			err(1, "semctl");
		return (0);
	}
	if (strcmp(op, "msgsnd") == 0) {
		struct { long mtype; char mtext[4]; } m = { 1, "ok" };
		if (msgsnd(id, &m, sizeof(m.mtext), IPC_NOWAIT) < 0)
			err(1, "msgsnd");
		return (0);
	}
	if (strcmp(op, "msgrcv") == 0) {
		struct { long mtype; char mtext[4]; } m;
		if (msgrcv(id, &m, sizeof(m.mtext), 0, IPC_NOWAIT) < 0)
			err(1, "msgrcv");
		return (0);
	}
	if (strcmp(op, "msgctl") == 0) {
		struct msqid_ds ds;
		if (msgctl(id, IPC_STAT, &ds) < 0)
			err(1, "msgctl");
		return (0);
	}
	if (strcmp(op, "rmshm") == 0) {
		if (shmctl(id, IPC_RMID, NULL) < 0)
			err(1, "shmctl IPC_RMID");
		return (0);
	}
	if (strcmp(op, "rmsem") == 0) {
		if (semctl(id, 0, IPC_RMID) < 0)
			err(1, "semctl IPC_RMID");
		return (0);
	}
	if (strcmp(op, "rmmsg") == 0) {
		if (msgctl(id, IPC_RMID, NULL) < 0)
			err(1, "msgctl IPC_RMID");
		return (0);
	}
	usage();
	return (2);
}

static int
cmd_mqueue(const char *name)
{
	int fd;

	fd = (int)syscall(SYS_mq_open, name, O_CREAT | O_RDWR, 0600, NULL);
	if (fd < 0)
		err(1, "mq_open %s", name);
	if (syscall(SYS_mq_close, fd) < 0)
		err(1, "mq_close %s", name);
	if (syscall(SYS_mq_unlink, name) < 0)
		err(1, "mq_unlink %s", name);
	return (0);
}

static int
cmd_mqueue_op(const char *op, const char *name)
{
	int fd;

	if (strcmp(op, "create") == 0) {
		fd = (int)syscall(SYS_mq_open, name, O_CREAT | O_RDWR, 0666,
		    NULL);
		if (fd < 0)
			err(1, "mq_open create %s", name);
		if (syscall(SYS_mq_close, fd) < 0)
			err(1, "mq_close %s", name);
		return (0);
	}
	if (strcmp(op, "open") == 0) {
		fd = (int)syscall(SYS_mq_open, name, O_RDWR, 0, NULL);
		if (fd < 0)
			err(1, "mq_open %s", name);
		if (syscall(SYS_mq_close, fd) < 0)
			err(1, "mq_close %s", name);
		return (0);
	}
	if (strcmp(op, "unlink") == 0) {
		if (syscall(SYS_mq_unlink, name) < 0)
			err(1, "mq_unlink %s", name);
		return (0);
	}
	usage();
	return (2);
}

static int
cmd_shm_open(const char *name)
{
	int fd;

	fd = shm_open(name, O_CREAT | O_RDWR, 0600);
	if (fd < 0)
		err(1, "shm_open %s", name);
	if (close(fd) < 0)
		err(1, "close %s", name);
	if (shm_unlink(name) < 0)
		err(1, "shm_unlink %s", name);
	return (0);
}

static int
cmd_varsym(const char *scope, const char *name, const char *val)
{
	int level;

	if (strcmp(scope, "sys") == 0)
		level = VARSYM_SYS;
	else if (strcmp(scope, "prison") == 0)
		level = VARSYM_PRISON;
	else if (strcmp(scope, "user") == 0)
		level = VARSYM_USER;
	else if (strcmp(scope, "proc") == 0)
		level = VARSYM_PROC;
	else
		usage();
	if (varsym_set(level, name, val) < 0)
		err(1, "varsym_set %s", scope);
	if (varsym_set(level, name, NULL) < 0)
		err(1, "varsym_set del %s", scope);
	return (0);
}

static const char *sigio_hit_path;
static void
sigio_handler(int sig __unused)
{
	int fd = open(sigio_hit_path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
	if (fd >= 0) {
		(void)write(fd, "hit\n", 4);
		close(fd);
	}
}

static int
cmd_sigio_wait(const char *readyfile, const char *hitfile)
{
	int fd;

	sigio_hit_path = hitfile;
	if (signal(SIGIO, sigio_handler) == SIG_ERR)
		err(1, "signal SIGIO");
	fd = open(readyfile, O_CREAT | O_WRONLY | O_TRUNC, 0644);
	if (fd < 0)
		err(1, "open %s", readyfile);
	close(fd);
	sleep(30);
	return (0);
}

static int
cmd_proc_probe(const char *op, const char *pidstr)
{
	pid_t pid = (pid_t)parse_ulong(pidstr, "pid");

	if (strcmp(op, "kill") == 0) {
		if (kill(pid, 0) < 0)
			err(1, "kill 0 %d", (int)pid);
		return (0);
	}
	if (strcmp(op, "sigcont") == 0) {
		if (kill(pid, SIGCONT) < 0)
			err(1, "kill SIGCONT %d", (int)pid);
		return (0);
	}
	if (strcmp(op, "ptrace") == 0) {
		int status;
		if (ptrace(PT_ATTACH, pid, 0, 0) < 0)
			err(1, "ptrace %d", (int)pid);
		waitpid(pid, &status, 0);
		ptrace(PT_DETACH, pid, (caddr_t)1, 0);
		return (0);
	}
	if (strcmp(op, "prio") == 0) {
		errno = 0;
		if (getpriority(PRIO_PROCESS, (id_t)pid) == -1 && errno != 0)
			err(1, "getpriority %d", (int)pid);
		return (0);
	}
	if (strcmp(op, "kqueue") == 0) {
		struct kevent ev, out;
		struct timespec ts = { 0, 0 };
		int kq, n;

		kq = kqueue();
		if (kq < 0)
			err(1, "kqueue");
		EV_SET(&ev, (uintptr_t)pid, EVFILT_PROC, EV_ADD | EV_ONESHOT,
		    NOTE_EXIT, 0, NULL);
		n = kevent(kq, &ev, 1, &out, 1, &ts);
		close(kq);
		if (n < 0)
			err(1, "kevent %d", (int)pid);
		if (n > 0 && (out.flags & EV_ERROR) && out.data != 0) {
			errno = (int)out.data;
			err(1, "kevent proc %d", (int)pid);
		}
		return (0);
	}
	if (strcmp(op, "sysctl") == 0 || strcmp(op, "args") == 0 ||
	    strcmp(op, "cwd") == 0 || strcmp(op, "pathname") == 0) {
		int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid };
		size_t len = 0;

		if (strcmp(op, "args") == 0)
			mib[2] = KERN_PROC_ARGS;
		else if (strcmp(op, "cwd") == 0)
			mib[2] = KERN_PROC_CWD;
		else if (strcmp(op, "pathname") == 0)
			mib[2] = KERN_PROC_PATHNAME;
		if (sysctl(mib, 4, NULL, &len, NULL, 0) < 0)
			err(1, "sysctl %s %d", op, (int)pid);
		if (len == 0)
			errx(1, "sysctl %s %d: No such process", op, (int)pid);
		return (0);
	}
	if (strcmp(op, "getpgid") == 0) {
		if (getpgid(pid) < 0)
			err(1, "getpgid %d", (int)pid);
		return (0);
	}
	if (strcmp(op, "getsid") == 0) {
		if (getsid(pid) < 0)
			err(1, "getsid %d", (int)pid);
		return (0);
	}
	if (strcmp(op, "lwkt") == 0) {
		int mib[3] = { CTL_KERN, KERN_PROC,
		    KERN_PROC_ALL | KERN_PROC_FLAG_LWKT };
		struct kinfo_proc *kp = NULL;
		size_t cap, len = 0, i, cnt;
		int tries;

		for (tries = 0; tries < 5; ++tries) {
			if (sysctl(mib, 3, NULL, &len, NULL, 0) < 0)
				err(1, "sysctl lwkt size");
			cap = len + 16 * sizeof(*kp);
			kp = realloc(kp, cap);
			if (kp == NULL)
				err(1, "realloc");
			len = cap;
			if (sysctl(mib, 3, kp, &len, NULL, 0) == 0)
				break;
			if (errno != ENOMEM)
				err(1, "sysctl lwkt");
		}
		if (tries == 5)
			err(1, "sysctl lwkt ENOMEM");
		cnt = len / sizeof(*kp);
		for (i = 0; i < cnt; ++i) {
			if (kp[i].kp_pid == -1) {
				free(kp);
				return (0);
			}
		}
		free(kp);
		errx(1, "sysctl lwkt: No kernel threads");
	}
	if (strcmp(op, "getaff") == 0) {
		cpumask_t mask;
		if (lwp_getaffinity(pid, -1, &mask) < 0)
			err(1, "lwp_getaffinity %d", (int)pid);
		return (0);
	}
	if (strcmp(op, "setaff") == 0) {
		cpumask_t mask;
		CPUMASK_ASSBIT(mask, 0);
		if (lwp_setaffinity(pid, -1, &mask) < 0)
			err(1, "lwp_setaffinity %d", (int)pid);
		return (0);
	}
	if (strcmp(op, "fsetown") == 0 || strcmp(op, "sigio-pgrp") == 0) {
		int pfd[2];
		pid_t owner = (strcmp(op, "sigio-pgrp") == 0) ? -pid : pid;

		if (pipe(pfd) < 0)
			err(1, "pipe");
		if (fcntl(pfd[0], F_SETOWN, owner) < 0) {
			int saved = errno;
			close(pfd[0]);
			close(pfd[1]);
			errno = saved;
			err(1, "F_SETOWN %d", (int)owner);
		}
		if (strcmp(op, "sigio-pgrp") == 0) {
			if (fcntl(pfd[0], F_SETFL, O_ASYNC) < 0)
				err(1, "F_SETFL O_ASYNC");
			if (write(pfd[1], "x", 1) != 1)
				err(1, "write sigio");
			usleep(100000);
		}
		close(pfd[0]);
		close(pfd[1]);
		return (0);
	}
	usage();
	return (2);
}

static int
cmd_readlink(const char *path)
{
	char buf[MAXPATHLEN];
	ssize_t n;

	n = readlink(path, buf, sizeof(buf) - 1);
	if (n < 0)
		err(1, "readlink %s", path);
	buf[n] = '\0';
	printf("%s\n", buf);
	return (0);
}

static int
cmd_reap_status(void)
{
	struct reaper_status st;

	memset(&st, 0, sizeof(st));
	if (procctl(P_PID, 0, PROC_REAP_STATUS, &st) < 0)
		err(1, "PROC_REAP_STATUS");
	printf("%u\n", (unsigned)st.flags);
	return (0);
}

static int
cmd_reap_release(void)
{
	if (procctl(P_PID, 0, PROC_REAP_RELEASE, NULL) < 0)
		err(1, "PROC_REAP_RELEASE");
	return (0);
}

static int
cmd_reap_acquire_exec(const char *exec_path, char **argv)
{
	if (procctl(P_PID, 0, PROC_REAP_ACQUIRE, NULL) < 0)
		err(1, "PROC_REAP_ACQUIRE");
	return (cmd_enter_payload(exec_path, "1\n", argv));
}

static int
cmd_init_reap(const char *readyfile, const char *reapedfile,
    const char *stopfile)
{
	struct reaper_status st;
	char buf[32];
	int fd, status;
	pid_t pid;

	memset(&st, 0, sizeof(st));
	if (procctl(P_PID, 0, PROC_REAP_STATUS, &st) < 0)
		err(1, "PROC_REAP_STATUS");
	if ((st.flags & (REAPER_STAT_OWNED | REAPER_STAT_NORELEASE)) !=
	    (REAPER_STAT_OWNED | REAPER_STAT_NORELEASE))
		errx(1, "expected OWNED|NORELEASE, got 0x%x", st.flags);
	if (procctl(P_PID, 0, PROC_REAP_RELEASE, NULL) == 0 || errno != EPERM)
		errx(1, "expected EPERM on PROC_REAP_RELEASE, got %d", errno);
	if (procctl(P_PID, 0, PROC_REAP_ACQUIRE, NULL) == 0 ||
	    errno != EALREADY)
		errx(1, "expected EALREADY on PROC_REAP_ACQUIRE, got %d", errno);

	fd = open(readyfile, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		err(1, "open %s", readyfile);
	snprintf(buf, sizeof(buf), "%d\n", (int)getpid());
	if (write_all(fd, buf, strlen(buf)) < 0)
		err(1, "write %s", readyfile);
	close(fd);

	while (access(stopfile, F_OK) != 0) {
		while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
			fd = open(reapedfile, O_WRONLY | O_CREAT | O_APPEND,
			    0644);
			if (fd >= 0) {
				snprintf(buf, sizeof(buf), "%d\n", (int)pid);
				(void)write_all(fd, buf, strlen(buf));
				close(fd);
			}
		}
		usleep(20000);
	}
	return (0);
}

static int
cmd_orphan_spawn(const char *infofile, const char *expstr,
    const char *codestr)
{
	struct reaper_status st;
	pid_t want_ppid, pid, cur_ppid;
	int code, fd, i;
	char buf[64];

	want_ppid = (pid_t)parse_ulong(expstr, "expect_ppid");
	code = (int)parse_ulong(codestr, "exit_code");
	memset(&st, 0, sizeof(st));
	if (procctl(P_PID, 0, PROC_REAP_STATUS, &st) < 0)
		err(1, "PROC_REAP_STATUS");
	if (st.flags != 0)
		errx(1, "worker unexpectedly owns reaper flags 0x%x", st.flags);
	if (procctl(P_PID, 0, PROC_REAP_RELEASE, NULL) == 0 ||
	    errno != ENOTCONN)
		errx(1, "expected ENOTCONN on worker release, got %d", errno);

	pid = fork();
	if (pid < 0)
		err(1, "fork");
	if (pid == 0) {
		cur_ppid = getppid();
		for (i = 0; i < 200 && cur_ppid != want_ppid; ++i) {
			usleep(10000);
			cur_ppid = getppid();
		}
		fd = open(infofile, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd < 0)
			_exit(2);
		snprintf(buf, sizeof(buf), "%d %d\n", (int)getpid(),
		    (int)cur_ppid);
		(void)write_all(fd, buf, strlen(buf));
		close(fd);
		_exit(0);
	}
	_exit(code);
}

static int
cmd_init_contend(const char *rolefile, const char *stopfile)
{
	struct reaper_status st;
	const char *role;
	int fd;

	memset(&st, 0, sizeof(st));
	if (procctl(P_PID, 0, PROC_REAP_STATUS, &st) < 0)
		err(1, "PROC_REAP_STATUS");
	if ((st.flags & (REAPER_STAT_OWNED | REAPER_STAT_NORELEASE)) ==
	    (REAPER_STAT_OWNED | REAPER_STAT_NORELEASE)) {
		if (procctl(P_PID, 0, PROC_REAP_RELEASE, NULL) == 0 ||
		    errno != EPERM)
			errx(1, "init release expected EPERM, got %d", errno);
		role = "init\n";
	} else if (st.flags == 0) {
		if (procctl(P_PID, 0, PROC_REAP_RELEASE, NULL) == 0 ||
		    errno != ENOTCONN)
			errx(1, "worker release expected ENOTCONN, got %d",
			    errno);
		role = "worker\n";
	} else {
		errx(1, "unexpected reaper flags 0x%x", st.flags);
	}
	fd = open(rolefile, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		err(1, "open %s", rolefile);
	if (write_all(fd, role, strlen(role)) < 0)
		err(1, "write %s", rolefile);
	close(fd);
	if (role[0] == 'i') {
		while (access(stopfile, F_OK) != 0)
			usleep(10000);
		return (0);
	}
	sleep(5);
	return (43);
}

static int
cmd_reap_fork_exec(const char *exec_path, char **argv)
{
	pid_t pid;
	int status;

	if (procctl(P_PID, 0, PROC_REAP_ACQUIRE, NULL) < 0)
		err(1, "PROC_REAP_ACQUIRE");
	pid = fork();
	if (pid < 0)
		err(1, "fork");
	if (pid == 0)
		return (cmd_enter_payload(exec_path, "1\n", argv));
	if (waitpid(pid, &status, 0) < 0)
		err(1, "waitpid");
	if (WIFEXITED(status))
		return (WEXITSTATUS(status));
	return (1);
}

static int
cmd_parent_join_ebusy(const char *self_path, const char *exec_path,
    const char *readyfile, const char *stopfile)
{
	pid_t pid;
	int fd, i, saved, status;

	pid = fork();
	if (pid < 0)
		err(1, "fork");
	if (pid == 0) {
		char *av[6] = {
			__DECONST(char *, self_path),
			__DECONST(char *, "init-reap"),
			__DECONST(char *, readyfile),
			__DECONST(char *, "/dev/null"),
			__DECONST(char *, stopfile),
			NULL
		};
		return (cmd_enter_payload(exec_path, "1\n", av));
	}
	for (i = 0; i < 200 && access(readyfile, F_OK) != 0; ++i)
		usleep(20000);
	if (access(readyfile, F_OK) != 0)
		errx(1, "child init did not become ready");

	fd = open(exec_path, O_WRONLY | O_TRUNC);
	if (fd < 0)
		err(1, "open %s", exec_path);
	if (write_all(fd, "1\n", 2) < 0)
		err(1, "write %s", exec_path);
	close(fd);

	execl("/usr/bin/false", "false", (char *)NULL);
	saved = errno;

	fd = open(stopfile, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0)
		close(fd);
	(void)waitpid(pid, &status, 0);
	if (saved != EBUSY)
		errx(1, "parent-join expected EBUSY (%d), got %d", EBUSY,
		    saved);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
		errx(1, "child init failed status=0x%x", status);
	printf("ebusy-ok\n");
	return (0);
}

int
main(int argc, char **argv)
{
	if (argc < 2)
		usage();
	if (strcmp(argv[1], "write") == 0 && argc == 4)
		return (cmd_write(argv[2], argv[3], 0));
	if (strcmp(argv[1], "append") == 0 && argc == 4)
		return (cmd_write(argv[2], argv[3], O_APPEND));
	if (strcmp(argv[1], "open-close") == 0 && argc == 3)
		return (cmd_open_close(argv[2]));
	if (strcmp(argv[1], "split-commit") == 0 && argc == 5)
		return (cmd_split_commit(argv[2], argv[3], argv[4]));
	if (strcmp(argv[1], "read-reload") == 0 && argc == 5)
		return (cmd_read_reload(argv[2], argv[3], argv[4]));
	if (strcmp(argv[1], "write-hold") == 0 && argc == 4)
		return (cmd_write_hold(argv[2], argv[3]));
	if (strcmp(argv[1], "wait") == 0 && argc == 5)
		return (cmd_wait(argv[2], argv[3], argv[4]));
	if (strcmp(argv[1], "socket") == 0 && argc == 3)
		return (cmd_socket(argv[2]));
	if (strcmp(argv[1], "unix-serve") == 0 && argc == 4)
		return (cmd_unix_serve(argv[2], argv[3]));
	if (strcmp(argv[1], "unix-connect") == 0 && argc == 4)
		return (cmd_unix_connect(argv[2], argv[3]));
	if (strcmp(argv[1], "unix-request") == 0 && argc == 3)
		return (cmd_unix_request(argv[2]));
	if (strcmp(argv[1], "access") == 0 && argc == 4)
		return (cmd_access(argv[2], argv[3]));
	if (strcmp(argv[1], "realpath") == 0 && argc == 3)
		return (cmd_realpath(argv[2]));
	if (strcmp(argv[1], "pty-run") == 0 && argc >= 3)
		return (cmd_pty_run(&argv[2]));
	if (strcmp(argv[1], "tty-inject") == 0 && argc == 3)
		return (cmd_tty_inject(argv[2]));
	if (strcmp(argv[1], "rename") == 0 && argc == 4)
		return (cmd_rename(argv[2], argv[3]));
	if (strcmp(argv[1], "link") == 0 && argc == 4)
		return (cmd_link(argv[2], argv[3]));
	if (strcmp(argv[1], "enter") == 0 && argc >= 4)
		return (cmd_enter_payload(argv[2], "0\n", &argv[3]));
	if (strcmp(argv[1], "enter-as") == 0 && argc >= 6)
		return (cmd_enter_as_payload(argv[2], argv[3], argv[4],
		    "0\n", &argv[5]));
	if (strcmp(argv[1], "exec-enter") == 0 && argc >= 4)
		return (cmd_enter_payload(argv[2], "1\n", &argv[3]));
	if (strcmp(argv[1], "exec-enter-as") == 0 && argc >= 6)
		return (cmd_enter_as_payload(argv[2], argv[3], argv[4],
		    "1\n", &argv[5]));
	if (strcmp(argv[1], "try-exec") == 0 && argc == 3)
		return (cmd_try_exec(argv[2]));
	if (strcmp(argv[1], "suid-check") == 0 && argc == 2)
		return (cmd_suid_check());
	if (strcmp(argv[1], "shared-zero") == 0 && argc == 3)
		return (cmd_shared_zero(argv[2]));
	if (strcmp(argv[1], "delayed-close") == 0 && argc == 5)
		return (cmd_delayed_close(argv[2], argv[3], argv[4]));
	if (strcmp(argv[1], "exec-fail-keep") == 0 && argc >= 5)
		return (cmd_exec_fail_keep(argv[2], argv[3], &argv[4]));
	if (strcmp(argv[1], "exec-passed-fd") == 0 && argc == 3)
		return (cmd_exec_passed_fd(argv[2]));
	if (strcmp(argv[1], "exec-self-nonet") == 0 && argc >= 4)
		return (cmd_exec_self_nonet(argv[2], &argv[3]));
	if (strcmp(argv[1], "probe-worker") == 0 && argc == 4)
		return (cmd_probe_worker(argv[2], argv[3]));
	if (strcmp(argv[1], "rfork-hold") == 0 && argc == 2)
		return (cmd_rfork_hold());
	if (strcmp(argv[1], "exec-dirfd") == 0 && argc >= 5)
		return (cmd_exec_dirfd(argv[2], argv[3], &argv[4]));
	if (strcmp(argv[1], "exec-fexec") == 0 && argc == 4)
		return (cmd_exec_fexec(argv[2], argv[3]));
	if (strcmp(argv[1], "jail-zombie") == 0 && argc == 6)
		return (cmd_jail_zombie(argv[2], argv[3], argv[4], argv[5]));
	if (strcmp(argv[1], "bind") == 0 && argc == 4)
		return (cmd_bind(argv[2], argv[3]));
	if (strcmp(argv[1], "jail-call") == 0 && argc >= 7)
		return (cmd_jail_call(argv[2], argv[3], argv[4], argv[5],
		    &argv[6]));
	if (strcmp(argv[1], "jail-attach") == 0 && argc >= 4)
		return (cmd_jail_attach(argv[2], &argv[3]));
	if (strcmp(argv[1], "jail-attach-mt") == 0 && argc == 3)
		return (cmd_jail_attach_mt(argv[2]));
	if (strcmp(argv[1], "jail-dirfd") == 0 && argc == 5)
		return (cmd_jail_dirfd(argv[2], argv[3], argv[4]));
	if (strcmp(argv[1], "jail-list-nul") == 0 && argc == 2)
		return (cmd_jail_list_nul());
	if (strcmp(argv[1], "jail-manyip") == 0 && argc >= 5)
		return (cmd_jail_manyip(argv[2], argv[3], &argv[4]));
	if (strcmp(argv[1], "run-as") == 0 && argc >= 5)
		return (cmd_run_as(argv[2], argv[3], &argv[4]));
	if (strcmp(argv[1], "sysv") == 0 && argc == 3)
		return (cmd_sysv(argv[2]));
	if (strcmp(argv[1], "sysv-mk") == 0 && argc == 3)
		return (cmd_sysv_mk(argv[2]));
	if (strcmp(argv[1], "sysv-op") == 0 && argc == 4)
		return (cmd_sysv_op(argv[2], argv[3]));
	if (strcmp(argv[1], "mqueue") == 0 && argc == 3)
		return (cmd_mqueue(argv[2]));
	if (strcmp(argv[1], "mqueue-op") == 0 && argc == 4)
		return (cmd_mqueue_op(argv[2], argv[3]));
	if (strcmp(argv[1], "shm-open") == 0 && argc == 3)
		return (cmd_shm_open(argv[2]));
	if (strcmp(argv[1], "varsym") == 0 && argc == 5)
		return (cmd_varsym(argv[2], argv[3], argv[4]));
	if (strcmp(argv[1], "proc-probe") == 0 && argc == 4)
		return (cmd_proc_probe(argv[2], argv[3]));
	if (strcmp(argv[1], "sigio-wait") == 0 && argc == 4)
		return (cmd_sigio_wait(argv[2], argv[3]));
	if (strcmp(argv[1], "ppid") == 0 && argc == 2) {
		printf("%d\n", (int)getppid());
		return (0);
	}
	if (strcmp(argv[1], "readlink") == 0 && argc == 3)
		return (cmd_readlink(argv[2]));
	if (strcmp(argv[1], "reap-status") == 0 && argc == 2)
		return (cmd_reap_status());
	if (strcmp(argv[1], "reap-release") == 0 && argc == 2)
		return (cmd_reap_release());
	if (strcmp(argv[1], "reap-acquire") == 0 && argc >= 3) {
		if (procctl(P_PID, getpid(), PROC_REAP_ACQUIRE, NULL) != 0)
			err(1, "PROC_REAP_ACQUIRE");
		execvp(argv[2], &argv[2]);
		err(127, "execvp(%s)", argv[2]);
	}
	if (strcmp(argv[1], "reap-acquire-exec") == 0 && argc >= 4)
		return (cmd_reap_acquire_exec(argv[2], &argv[3]));
	if (strcmp(argv[1], "init-reap") == 0 && argc == 5)
		return (cmd_init_reap(argv[2], argv[3], argv[4]));
	if (strcmp(argv[1], "init-contend") == 0 && argc == 4)
		return (cmd_init_contend(argv[2], argv[3]));
	if (strcmp(argv[1], "reap-fork-exec") == 0 && argc >= 4)
		return (cmd_reap_fork_exec(argv[2], &argv[3]));
	if (strcmp(argv[1], "parent-join-ebusy") == 0 && argc == 5)
		return (cmd_parent_join_ebusy(argv[0], argv[2], argv[3],
		    argv[4]));
	if (strcmp(argv[1], "orphan-spawn") == 0 && argc == 5)
		return (cmd_orphan_spawn(argv[2], argv[3], argv[4]));
	usage();
}
