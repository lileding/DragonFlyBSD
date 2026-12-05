/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * jftest: helper for jailfs regression tests.
 */
#include <sys/types.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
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
	    "  jftest read-reload <file> <pid> <target_pids>\n");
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
	usage();
}
