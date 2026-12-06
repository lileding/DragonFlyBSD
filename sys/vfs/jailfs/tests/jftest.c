/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * jftest: helper for jailfs regression tests.
 */
#include <sys/types.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <sys/time.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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
	    "  jftest rename <src> <dst>\n"
	    "  jftest link <src> <dst>\n"
	    "  jftest enter <pids_file> <cmd> [args...]\n");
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
cmd_enter(const char *pids_path, char **argv)
{
	int fd;

	fd = open(pids_path, O_WRONLY | O_TRUNC);
	if (fd < 0)
		err(1, "open %s", pids_path);
	if (write_all(fd, "0\n", 2) < 0)
		err(1, "write %s", pids_path);
	if (close(fd) < 0)
		err(1, "close %s", pids_path);
	execv(argv[0], argv);
	err(1, "execv %s", argv[0]);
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
	if (strcmp(argv[1], "rename") == 0 && argc == 4)
		return (cmd_rename(argv[2], argv[3]));
	if (strcmp(argv[1], "link") == 0 && argc == 4)
		return (cmd_link(argv[2], argv[3]));
	if (strcmp(argv[1], "enter") == 0 && argc >= 4)
		return (cmd_enter(argv[2], &argv[3]));
	usage();
}
