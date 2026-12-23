/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * svcd: starts services from the root namespace on behalf of root processes
 * that live elsewhere.  A process can never move up in the namespace tree,
 * so svc(8) cannot do this by itself.
 *
 * Request:	the number of arguments and the arguments, each terminated
 *		by NUL, followed by a half-close.  The first argument is
 *		"svc", followed by those of svc(8), or "rc", followed by the
 *		path and the arguments of an rc.d script.
 * Reply:	the output, a NUL, and the exit code terminated by a newline.
 */

#include "svc.h"

#include <sys/resource.h>
#include <login_cap.h>
#include <paths.h>
#include <poll.h>
#include <syslog.h>

#define SVCD_SOCKET	"/var/run/svcd.sk"
#define SVCD_PIDFILE	"/var/run/svcd.pid"
#define SVCD_SVC	"/sbin/svc"
/* Same as /etc/rc, so that services do not depend on how they are started. */
#define SVCD_PATH	"/sbin:/bin:/usr/sbin:/usr/bin"
#define SVCD_REQ_MAX	(1024 * 1024)

extern char **environ;

static int
svcd_address(struct sockaddr_un *sou)
{
	bzero(sou, sizeof(*sou));
	sou->sun_family = AF_UNIX;
	strlcpy(sou->sun_path, SVCD_SOCKET, sizeof(sou->sun_path));
	return (offsetof(struct sockaddr_un, sun_path) +
	    strlen(sou->sun_path) + 1);
}

static int
write_all(int fd, const void *buf, size_t len)
{
	const char *p = buf;
	ssize_t n;

	while (len > 0) {
		n = write(fd, p, len);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return (-1);
		}
		p += n;
		len -= (size_t)n;
	}
	return (0);
}

/*
 * Client
 */
static int
check_absolute(command_t *cmd, const char *what, const char *path)
{
	if (path == NULL || path[0] == '/')
		return (0);
	fprintf(cmd->fp, "%s \"%s\" must be an absolute path when the service "
	    "is started by svcd\n", what, path);
	return (1);
}

static int
send_request(int fd, const char *type, int ac, char **av)
{
	char count[16];
	int i, len;

	len = snprintf(count, sizeof(count), "%d", ac);
	if (write_all(fd, count, (size_t)len + 1) != 0 ||
	    write_all(fd, type, strlen(type) + 1) != 0)
		return (-1);
	for (i = 1; i < ac; ++i) {
		if (write_all(fd, av[i], strlen(av[i]) + 1) != 0)
			return (-1);
	}
	return (shutdown(fd, SHUT_WR));
}

/*
 * Copy the output and return the exit code, or -1 if the reply is incomplete.
 */
static int
read_reply(int fd, FILE *fp)
{
	char buf[4096], status[8], *end;
	size_t slen = 0;
	ssize_t n, i;
	int in_status = 0;
	long rc;

	while ((n = read(fd, buf, sizeof(buf))) != 0) {
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return (-1);
		}
		for (i = 0; i < n; ++i) {
			if (in_status == 0) {
				if (buf[i] == '\0')
					in_status = 1;
				else
					putc(buf[i], fp);
			} else if (slen < sizeof(status) - 1) {
				status[slen++] = buf[i];
			}
		}
		fflush(fp);
	}
	if (slen < 2 || status[slen - 1] != '\n')
		return (-1);
	status[slen] = '\0';
	rc = strtol(status, &end, 10);
	if (*end != '\n' || rc < 0 || rc > 255)
		return (-1);
	return ((int)rc);
}

/*
 * Have svcd run a request, av[0] is replaced by its type.
 */
static int
forward(command_t *cmd, const char *type, int ac, char **av)
{
	struct sockaddr_un sou;
	int fd, len, rc;

	len = svcd_address(&sou);
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0 || connect(fd, (void *)&sou, len) < 0) {
		fprintf(cmd->fp, "Unable to connect to svcd, which starts "
		    "services from outside of the root namespace: %s\n",
		    strerror(errno));
		if (fd >= 0)
			close(fd);
		return (1);
	}
	/* If svcd hung up early, its reply tells why. */
	(void)send_request(fd, type, ac, av);
	rc = read_reply(fd, cmd->fp);
	close(fd);
	if (rc < 0) {
		fprintf(cmd->fp, "Lost the connection to svcd, the service "
		    "may or may not have been started\n");
		return (1);
	}
	return (rc);
}

int
svcd_forward_rc(command_t *cmd)
{
	if (cmd->label == NULL || cmd->ext_ac == 0) {
		fprintf(cmd->fp, "rc requires a script and an argument\n");
		return (1);
	}
	if (check_absolute(cmd, "script", cmd->label) != 0)
		return (1);
	return (forward(cmd, "rc", cmd->ext_ac + 2,
	    cmd->orig_av + cmd->orig_ac - cmd->ext_ac - 2));
}

int
svcd_forward(command_t *cmd)
{
	if (cmd->foreground) {
		fprintf(cmd->fp, "-f and -d are not available when the "
		    "service is started by svcd\n");
		return (1);
	}
	if (check_absolute(cmd, "-p", cmd->piddir) != 0 ||
	    check_absolute(cmd, "-l", cmd->logfile) != 0 ||
	    check_absolute(cmd, "-c", cmd->rootdir) != 0 ||
	    check_absolute(cmd, "-j", cmd->jaildir) != 0)
		return (1);
	if (cmd->ext_ac > 0 && strchr(cmd->ext_av[0], '/') != NULL &&
	    check_absolute(cmd, "command", cmd->ext_av[0]) != 0)
		return (1);
	return (forward(cmd, "svc", cmd->orig_ac, cmd->orig_av));
}

/*
 * Server
 */
static void
reply(int fd, const char *output, int rc)
{
	char status[8];
	int len;

	/* Nobody is left to tell if the client is gone. */
	len = snprintf(status, sizeof(status), "%c%d\n", '\0', rc);
	if (write_all(fd, output, strlen(output)) == 0)
		(void)write_all(fd, status, (size_t)len);
}

/*
 * Read a request into a NULL-terminated argument vector.  Returns NULL if it
 * is malformed, in particular if the client went away halfway through.
 */
static char **
read_request(int fd)
{
	char *buf, *p, *end, *cend, **av;
	size_t len = 0;
	ssize_t n;
	long ac, i;

	if ((buf = malloc(SVCD_REQ_MAX)) == NULL)
		return (NULL);
	while (len < SVCD_REQ_MAX &&
	    (n = read(fd, buf + len, SVCD_REQ_MAX - len)) != 0) {
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return (NULL);
		}
		len += (size_t)n;
	}
	if (len == 0 || len == SVCD_REQ_MAX || buf[len - 1] != '\0')
		return (NULL);
	end = buf + len;
	ac = strtol(buf, &cend, 10);
	if (cend == buf || *cend != '\0' || ac < 1 || ac > (long)len)
		return (NULL);
	if ((av = calloc((size_t)ac + 1, sizeof(*av))) == NULL)
		return (NULL);
	p = cend + 1;
	for (i = 0; i < ac; ++i) {
		if (p == end)
			return (NULL);
		av[i] = p;
		p += strlen(p) + 1;
	}
	return (p == end ? av : NULL);
}

/*
 * Copy available output to the client.  Returns 0 at the end of the output.
 */
static int
copy_output(int from, int to)
{
	char buf[4096];
	ssize_t n, i, len;

	n = read(from, buf, sizeof(buf));
	if (n <= 0)
		return (n < 0 && errno == EINTR);
	/* NUL ends the output */
	for (i = len = 0; i < n; ++i) {
		if (buf[i] != '\0')
			buf[len++] = buf[i];
	}
	/* Keep draining for the command's sake if the client is gone. */
	(void)write_all(to, buf, (size_t)len);
	return (1);
}

/*
 * Run a command and copy its output to the client.  Returns the exit code
 * and the descriptor its output can still be read from, or -1.
 */
static int
run_command(int fd, const char *path, char **av, int *outputp)
{
	struct pollfd pfd;
	pid_t pid, wpid;
	int fds[2], open_output = 1, status;

	*outputp = -1;
	if (pipe2(fds, O_CLOEXEC) < 0 || (pid = fork()) < 0) {
		syslog(LOG_ERR, "unable to run %s: %m", path);
		return (1);
	}
	if (pid == 0) {
		signal(SIGPIPE, SIG_DFL);
		dup2(fds[1], 1);
		dup2(fds[1], 2);
		execv(path, av);
		fprintf(stderr, "unable to execute %s: %s\n", path,
		    strerror(errno));
		_exit(127);
	}
	close(fds[1]);

	/*
	 * The command may leave a demon behind that keeps the pipe open, so
	 * finish when the command exits and not at the end of the output.
	 */
	pfd.fd = fds[0];
	pfd.events = POLLIN;
	while ((wpid = waitpid(pid, &status, open_output ? WNOHANG : 0)) == 0 ||
	    (wpid < 0 && errno == EINTR)) {
		if (open_output && poll(&pfd, 1, 50) > 0)
			open_output = copy_output(fds[0], fd);
	}
	while (open_output && poll(&pfd, 1, 0) > 0)
		open_output = copy_output(fds[0], fd);
	*outputp = fds[0];
	if (wpid < 0)
		return (1);
	return (WIFEXITED(status) ? WEXITSTATUS(status) :
	    128 + WTERMSIG(status));
}

static void
serve(int fd)
{
	char **av;
	char buf[4096];
	uid_t uid;
	gid_t gid;
	int output = -1, rc;

	if (getpeereid(fd, &uid, &gid) != 0 || uid != 0) {
		reply(fd, "svcd: Permission denied\n", 1);
	} else if ((av = read_request(fd)) == NULL) {
		reply(fd, "svcd: malformed request\n", 1);
	} else if (strcmp(av[0], "svc") == 0) {
		rc = run_command(fd, SVCD_SVC, av, &output);
		reply(fd, "", rc);
	} else if (strcmp(av[0], "rc") == 0 && av[1] != NULL &&
	    av[1][0] == '/' && av[2] != NULL) {
		rc = run_command(fd, av[1], av + 1, &output);
		reply(fd, "", rc);
	} else {
		reply(fd, "svcd: unknown request\n", 1);
	}
	close(fd);

	/*
	 * A demon started without svc may still write to the pipe, which
	 * must not kill it.
	 */
	while (output >= 0 && (read(output, buf, sizeof(buf)) > 0 ||
	    errno == EINTR))
		errno = 0;
}

static int
open_socket(void)
{
	struct sockaddr_un sou;
	int fd, len;

	len = svcd_address(&sou);
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return (-1);
	(void)unlink(SVCD_SOCKET);
	umask(0133);
	if (bind(fd, (void *)&sou, len) < 0 ||
	    chown(SVCD_SOCKET, 0, 0) < 0 || listen(fd, 64) < 0) {
		close(fd);
		return (-1);
	}
	umask(022);
	return (fd);
}

static int
open_pidfile(void)
{
	char buf[16];
	int fd, len;

	fd = open(SVCD_PIDFILE, O_RDWR | O_CREAT | O_EXLOCK | O_NONBLOCK |
	    O_CLOEXEC, 0644);
	if (fd < 0)
		return (-1);
	len = snprintf(buf, sizeof(buf), "%d\n", (int)getpid());
	if (ftruncate(fd, 0) < 0 || write_all(fd, buf, (size_t)len) != 0) {
		close(fd);
		return (-1);
	}
	return (fd);
}

/*
 * Give services the same surroundings as those started by /etc/rc.
 */
static int
setup_environment(void)
{
	static char *empty[] = { NULL };
	login_cap_t *lc;

	environ = empty;
	if (setenv("PATH", SVCD_PATH, 1) != 0 || setenv("HOME", "/", 1) != 0 ||
	    chdir("/") != 0)
		return (-1);
	umask(022);
	if ((lc = login_getclassbyname("daemon", NULL)) != NULL) {
		setusercontext(lc, NULL, 0,
		    LOGIN_SETPRIORITY | LOGIN_SETRESOURCES);
		login_close(lc);
	}
	return (0);
}

int
svcd_main(int ac)
{
	struct sigaction sa;
	int fd, lfd, nfd, pfd;

	/* init provides neither standard descriptors nor a session */
	while ((nfd = open(_PATH_DEVNULL, O_RDWR)) >= 0 && nfd <= 2)
		;
	if (nfd < 0)
		return (1);
	closefrom(3);
	openlog("svcd", LOG_PID | LOG_PERROR, LOG_DAEMON);

	/* init appends the name of the ttys(5) entry */
	if (ac > 2) {
		fprintf(stderr, "usage: svcd\n");
		return (1);
	}
	if (geteuid() != 0) {
		syslog(LOG_ERR, "must be run by root");
		return (1);
	}
	if (jailfs_outside_root()) {
		syslog(LOG_ERR, "must be run in the root namespace");
		return (1);
	}
	if ((pfd = open_pidfile()) < 0) {
		if (errno == EWOULDBLOCK)
			syslog(LOG_ERR, "already running");
		else
			syslog(LOG_ERR, "%s: %m", SVCD_PIDFILE);
		return (1);
	}
	if (setup_environment() != 0) {
		syslog(LOG_ERR, "unable to set up the environment: %m");
		return (1);
	}
	if ((lfd = open_socket()) < 0) {
		syslog(LOG_ERR, "%s: %m", SVCD_SOCKET);
		return (1);
	}

	/* Exited request processes need no attention. */
	bzero(&sa, sizeof(sa));
	sa.sa_handler = SIG_DFL;
	sa.sa_flags = SA_NOCLDWAIT;
	sigaction(SIGCHLD, &sa, NULL);

	if ((nfd = open(_PATH_DEVNULL, O_RDWR)) < 0) {
		syslog(LOG_ERR, "%s: %m", _PATH_DEVNULL);
		return (1);
	}
	dup2(nfd, 0);
	dup2(nfd, 1);
	dup2(nfd, 2);
	close(nfd);

	for (;;) {
		fd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
		if (fd < 0) {
			if (errno != EINTR && errno != ECONNABORTED) {
				syslog(LOG_ERR, "accept: %m");
				sleep(1);
			}
			continue;
		}
		switch (fork()) {
		case -1:
			syslog(LOG_ERR, "fork: %m");
			break;
		case 0:
			/* Let init restart svcd while a request is running. */
			close(lfd);
			close(pfd);
			setsid();
			signal(SIGCHLD, SIG_DFL);
			serve(fd);
			_exit(0);
		default:
			break;
		}
		close(fd);
	}
}
