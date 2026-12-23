/*
 * Copyright (c) 2014 The DragonFly Project.  All rights reserved.
 *
 * This code is derived from software contributed to The DragonFly Project
 * by Matthew Dillon <dillon@backplane.com>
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
/*
 * Handle remote listen/connect and parsing operations.
 */

#include "svc.h"

#include <poll.h>
#include <stdatomic.h>
#include <paths.h>

extern char **environ;

pthread_mutex_t serial_mtx;

/*
 * Protects the log buffer and log file of InitCmd, and is taken after
 * serial_mtx.  The logger thread must not need serial_mtx: its holder may be
 * waiting for room in the log pipe, which only the logger thread provides.
 */
static pthread_mutex_t log_mtx = PTHREAD_MUTEX_INITIALIZER;
time_t LastStart;	/* uptime */
time_t LastStop;	/* uptime */
pid_t DirectPid = -1;
runstate_t RunState = RS_STOPPED;
command_t *InitCmd;
int RestartCounter;

/*
 * init -w: the output of the start command is copied to the caller until the
 * command exits, and to the log all the time.
 */
#define START_OUTPUT_MAX	65536

static int StartPipe[2] = { -1, -1 };
static int StartOutput = -1;		/* standard output of the caller */
static int StartNotify = -1;		/* takes the exit code */
static int StartStatus;
static atomic_int StartDone;		/* StartStatus is valid */
static atomic_int StartReported;	/* the caller has been told */

static int StopActive;
static int StopKillAll;
static int StopTimo;
static time_t StopDeadline;
static pthread_cond_t StateCond;	/* RunState or exit_mode changed */
static int RestartActive;	/* restarts in progress, overrides exit_mode */
static int ExitRequested;	/* exit directive, overrides RestartActive */

/*
 * Signals the service demon acts on, and what the service gets instead.
 */
static sigset_t DemonSignals;
static sigset_t OrigMask;
static struct sigaction OrigTerm;
static struct sigaction OrigHup;

static void state_cond_init(void);
static void state_wait(int seconds);
static void *logger_thread(void *arg);
static void *start_thread(void *arg);
static void setup_signals(command_t *cmd);
static void restore_signals(void);
static void *signal_thread(void *arg);
static void start_finished(int status);
static int write_all(int fd, const void *buf, size_t len);
static void setstate_stopped(command_t *cmd, struct timespec *ts);
static int setup_gid(command_t *cmd);
static int setup_uid(command_t *cmd);
static int setup_jail(command_t *cmd);
static int setup_chroot(command_t *cmd);
static int setup_devfs(command_t *cmd, const char *dir, int domount);
static int escapewrite(FILE *fp, char *buf, int n, int *statep);

int
execute_init(command_t *cmd)
{
        char buf[32];
        pid_t pid;
	pid_t stoppingpid = -1;
	pthread_t logtd;
	pthread_t starttd;
	pthread_t sigtd;
	int lfd;	/* unix domain listen socket */
	int pfd;	/* pid file */
	int xfd;
	int rc;
	int fds[2];
	char c;

	if (cmd->label == NULL || cmd->ext_ac == 0) {
		fprintf(cmd->fp, "init requires a label and command\n");
		return 1;
	}
	if (cmd->wait_start && cmd->foreground) {
		fprintf(cmd->fp, "-w cannot be combined with -f or -d\n");
		return 1;
	}
	if (cmd->wait_start == 0) {
		fprintf(cmd->fp, "initializing new service: %s\n",
			cmd->label);
	}

	if ((xfd = open("/dev/null", O_RDWR)) < 0) {
		fprintf(cmd->fp, "Unable to open /dev/null: %s\n",
			strerror(errno));
		return 1;
	}

	/*
	 * Setup pidfile and unix domain listen socket and lock the
	 * pidfile.
	 */
	rc = setup_pid_and_socket(cmd, &lfd, &pfd);
	if (rc) {
		close(xfd);
		return rc;
	}
	if (cmd->termkill_timo < 0)
		cmd->termkill_timo = 10;
	if (jailfs_reclaim_ns(cmd, cmd->label) != 0) {
		/* Keep the files, exit and init use them to try again. */
		close(lfd);
		close(pfd);
		close(xfd);
		return 1;
	}
	if (jailfs_init_ns(cmd) != 0) {
		remove_pid_and_socket(cmd, cmd->label);
		close(lfd);
		close(pfd);
		close(xfd);
		return 1;
	}
	if (cmd->jailfs_path == NULL &&
	    (cmd->jailfs_caps != NULL || cmd->jailfs_vis != NULL ||
	     cmd->jailfs_iso != NULL || cmd->jailfs_conf != NULL ||
	     cmd->jailfs_ipv4 != NULL || cmd->jailfs_ipv6 != NULL)) {
		fprintf(cmd->fp,
			"svc %s: -C/-V/-I/-O and -k ip= require an active jailfs namespace\n",
			cmd->label);
		remove_pid_and_socket(cmd, cmd->label);
		close(lfd);
		close(pfd);
		close(xfd);
		return 1;
	}

	/*
	 * Detach the service
	 */
	if (cmd->foreground) {
		/*
		 * Stay in foreground.
		 */
		fds[0] = -1;
		fds[1] = -1;
		pid = 0;
	} else {
		if (pipe(fds) < 0) {
			fprintf(cmd->fp, "Unable to create pipe: %s\n",
				strerror(errno));
			jailfs_cleanup_ns(cmd);
			remove_pid_and_socket(cmd, cmd->label);
			close(lfd);
			close(pfd);
			close(xfd);
			return 1;
		}
		fflush(cmd->fp);
		pid = fork();
	}

	if (pid != 0) {
                /*
                 * Parent
                 */
		close(fds[1]);
                if (pid < 0) {
                        fprintf(cmd->fp, "fork failed: %s\n", strerror(errno));
			jailfs_cleanup_ns(cmd);
			remove_pid_and_socket(cmd, cmd->label);
			close(lfd);
			close(pfd);
			close(fds[0]);
			close(xfd);
			return 1;
                } else {
			/*
			 * Fill-in pfd before returning.
			 */
			snprintf(buf, sizeof(buf), "%d\n", (int)pid);
			write(pfd, buf, strlen(buf));
		}
		close(lfd);
		close(pfd);

		/*
		 * Wait for child to completely detach from the tty
		 * before returning.  It exits without a word if it could
		 * not be set up.
		 */
		rc = (read(fds[0], &c, 1) == 1) ? 0 : 1;
		if (rc == 0 && cmd->wait_start) {
			/* followed by the exit code of the command */
			rc = (read(fds[0], &c, 1) == 1) ? (unsigned char)c : 1;
		}
		close(fds[0]);

		return rc;
        }

	/*
	 * Forked child is now the service demon.
	 *
	 * Enter our namespace while errors can still be reported, then
	 * detach from terminal, scrap tty, set process title.
	 */
	setup_signals(cmd);
	if (jailfs_enter_parent(cmd) != 0) {
		fprintf(cmd->fp, "unable to enter jailfs \"%s\": %s\n",
			cmd->jailfs_parent, strerror(errno));
		jailfs_cleanup_ns(cmd);
		remove_pid_and_socket(cmd, cmd->label);
		exit(1);
	}
	if (cmd->proctitle) {
		setproctitle("%s - %s", cmd->label, cmd->proctitle);
	} else {
		setproctitle("%s", cmd->label);
	}
	if (cmd->mountdev) {
		if (cmd->jaildir)
			setup_devfs(cmd, cmd->jaildir, 1);
		else if (cmd->rootdir)
			setup_devfs(cmd, cmd->rootdir, 1);
	}

	if (cmd->foreground == 0) {
		close(fds[0]);
		fds[0] = -1;
	}

	if (cmd->wait_start) {
		StartOutput = fcntl(1, F_DUPFD_CLOEXEC, 3);
		StartNotify = fds[1];
		if (StartOutput < 0 || pipe2(StartPipe, O_CLOEXEC) < 0) {
			fprintf(cmd->fp, "unable to wait for the command: %s\n",
				strerror(errno));
			jailfs_cleanup_ns(cmd);
			remove_pid_and_socket(cmd, cmd->label);
			exit(1);
		}
	}

	if (xfd != 0)				/* scrap tty inputs */
		dup2(xfd, 0);
	if (cmd->foreground == 0) {
		int tfd;

		if (xfd != 1)			/* scrap tty outputs */
			dup2(xfd, 1);
		if (xfd != 2)
			dup2(xfd, 2);

		if ((tfd = open("/dev/tty", O_RDWR)) >= 0) {
			ioctl(tfd, TIOCNOTTY, 0);	/* no controlling tty */
			close(tfd);
		}
		setsid();				/* new session */
	}

	/*
	 * Setup log file.  The log file must not use descriptors 0, 1, or 2.
	 */
	if (cmd->logfile && strcmp(cmd->logfile, "/dev/null") == 0)
		cmd->logfd = -1;
	else if (cmd->logfile)
		cmd->logfd = open(cmd->logfile, O_WRONLY|O_CREAT|O_APPEND, 0640);
	else if (cmd->foreground)
		cmd->logfd = dup(1);
	else
		cmd->logfd = -1;

	/*
	 * Signal parent that we are completely detached now.
	 */
	c = 1;
	if (cmd->foreground == 0) {
		write(fds[1], &c, 1);
		if (cmd->wait_start == 0)
			close(fds[1]);
		fds[1] = -1;
	}
	InitCmd = cmd;

	/*
	 * Setup log pipe.  The logger thread copies the pipe to a buffer
	 * for the 'log' directive and also writes it to logfd.
	 */
	pipe(cmd->logfds);
	if (cmd->fp != stdout)
		fclose(cmd->fp);
	cmd->fp = fdopen(cmd->logfds[1], "w");

	if (xfd > 2) {
		close(xfd);
		xfd = -1;
	}

	pthread_cond_init(&cmd->logcond, NULL);
	state_cond_init();

	/*
	 * Start accept thread for unix domain listen socket.
	 */
	pthread_mutex_lock(&serial_mtx);
	pthread_create(&logtd, NULL, logger_thread, cmd);
	remote_listener(cmd, lfd);
	pthread_create(&sigtd, NULL, signal_thread, NULL);

	/*
	 * Become the reaper for all children recursively.
	 */
	if (procctl(P_PID, getpid(), PROC_REAP_ACQUIRE, NULL) < 0) {
		fprintf(cmd->fp, "svc is unable to become the "
				 "reaper for its children\n");
		fflush(cmd->fp);
	}

	/*
	 * Initial service start
	 */
	if (cmd->wait_start)
		pthread_create(&starttd, NULL, start_thread, cmd);
	rc = execute_start(cmd);
	if (cmd->wait_start) {
		close(StartPipe[1]);
		StartPipe[1] = -1;
		if (rc != 0)
			start_finished(1);
	}

	/*
	 * Main loop is the reaper
	 */
	for (;;) {
		union reaper_info info;
		struct timespec ts;
		int status;
		int dt;
		int jpop;
		int kill_all;
		pid_t usepid;

		/*
		 * If we are running just block doing normal reaping,
		 * if we are stopping we have to poll for reaping while
		 * we handle stopping.
		 */
		fflush(cmd->fp);
		if (RunState == RS_STARTED) {
			pthread_mutex_unlock(&serial_mtx);
			pid = wait3(&status, 0, NULL);
			pthread_mutex_lock(&serial_mtx);
		} else {
			pid = wait3(&status, WNOHANG, NULL);
		}
		clock_gettime(CLOCK_MONOTONIC_FAST, &ts);

		if (pid > 0) {
			if (pid == DirectPid) {
				fprintf(cmd->fp,
					"svc %s: lost direct child %d\n",
					cmd->label, pid);
				fflush(cmd->fp);
				DirectPid = -1;
				start_finished(WIFEXITED(status) ?
				    WEXITSTATUS(status) :
				    128 + WTERMSIG(status));
				if (cmd->restart_some &&
				    !(StopActive && StopKillAll)) {
					setstate_stopped(cmd, &ts);
				} /* else still considered normal run state */
			} else if (cmd->debug) {
				/*
				 * Reap random disconnected child, but don't
				 * spew to the log unless debugging is
				 * enabled.
				 */
				fprintf(cmd->fp,
					"svc %s: reap indirect child %d\n",
					cmd->label,
					(int)pid);
			}
		}

		/*
		 * Calculate the pid to potentially act on and/or
		 * determine if any children still exist.
		 */
		kill_all = StopActive ? StopKillAll : !cmd->restart_some;
		if (DirectPid >= 0) {
			usepid = DirectPid;
		} else if (kill_all &&
			   procctl(P_PID, getpid(),
				   PROC_REAP_STATUS, &info) == 0) {
			usepid = info.status.pid_head;
		} else {
			usepid = -1;
		}
		if (cmd->debug) {
			fprintf(stderr, "svc %s: usepid %d\n",
				cmd->label, usepid);
			fflush(stderr);
		}

		/*
		 * Check whether any namespace descendants remain.
		 */
		jpop = (kill_all && cmd->jailfs_path != NULL) ?
		    jailfs_is_populated(cmd->jailfs_path) : 0;
		if (usepid < 0 && jpop == 0) {
			setstate_stopped(cmd, &ts);
		} else if (stoppingpid != usepid &&
			   (RunState == RS_STOPPING2 ||
			    RunState == RS_STOPPING3)) {
			RunState = RS_STOPPING1;
		}
		stoppingpid = usepid;

		/*
		 * State machine
		 */
		switch(RunState) {
		case RS_STARTED:
			if (usepid < 0 && jpop == 0) {
				setstate_stopped(cmd, &ts);
			} else if (pid < 0 && jpop != 0) {
				pthread_mutex_unlock(&serial_mtx);
				usleep(100000);
				pthread_mutex_lock(&serial_mtx);
			}
			break;
		case RS_STOPPED:
			dt = (int)(ts.tv_sec - LastStop);

			if (cmd->exit_mode &&
			    (RestartActive == 0 || ExitRequested)) {
				/*
				 * Service demon was told to exit on service
				 * stop (-x passed to init).  Ensure all
				 * remaining descendants are stopped before
				 * tearing down the supervisor.
				 */
				int live = (DirectPid > 0) ||
				    (procctl(P_PID, getpid(),
				        PROC_REAP_STATUS, &info) == 0 &&
				        info.status.pid_head > 0) ||
				    (cmd->jailfs_path != NULL &&
				        jailfs_is_populated(cmd->jailfs_path) != 0);
				if (live) {
					StopActive = 1;
					StopKillAll = 1;
					StopTimo = (cmd->termkill_timo >= 0) ?
					    cmd->termkill_timo : 10;
					StopDeadline = ts.tv_sec + StopTimo;
					RunState = RS_STOPPING1;
					break;
				}
				fprintf(cmd->fp,
					"svc %s: service demon exiting\n",
					cmd->label);
				goto exitloop;
			} else if (cmd->manual_stop) {
				/*
				 * Service demon was told to stop via
				 * commanded (not automatic) action.  We
				 * do not auto-restart the service in
				 * this situation.
				 */
				state_wait((dt < 0 || dt > 60) ? 60 : 1);
			} else if (cmd->restart_some || cmd->restart_all) {
				/*
				 * Handle automatic restarts
				 */
				if (dt > cmd->restart_timo) {
					execute_start(cmd);
				} else {
					state_wait(1);
				}
			} else {
				/*
				 * No automatic restart was configured,
				 * wait for commanded action.
				 */
				state_wait((dt < 0 || dt > 60) ? 60 : 1);
			}
			break;
		case RS_STOPPING1:
			if (!StopActive) {
				StopActive = 1;
				StopKillAll = !cmd->restart_some;
				StopTimo = (cmd->termkill_timo >= 0) ?
				    cmd->termkill_timo : 10;
				StopDeadline = ts.tv_sec + StopTimo;
			}
			RunState = RS_STOPPING2;
			/* fall through */
		case RS_STOPPING2:
			if (StopTimo != 0 && ts.tv_sec <= StopDeadline) {
				if (stoppingpid > 0) {
					kill(stoppingpid, SIGTERM);
					fprintf(cmd->fp, "svc %s: sigterm %d\n",
						cmd->label, stoppingpid);
				}
				RunState = RS_STOPPING3;
				state_wait(1);
				break;
			}
			RunState = RS_STOPPING3;
			/* fall through */
		case RS_STOPPING3:
			if (StopTimo == 0 || ts.tv_sec > StopDeadline) {
				if (StopKillAll && cmd->jailfs_path != NULL) {
					fprintf(cmd->fp,
						"svc %s: jail.kill %s\n",
						cmd->label, cmd->jailfs_path);
					jailfs_kill_ns(cmd->jailfs_path);
				}
				if (stoppingpid > 0) {
					fprintf(cmd->fp, "svc %s: sigkill %d\n",
						cmd->label, stoppingpid);
					kill(stoppingpid, SIGKILL);
				}
			}
			state_wait(1);
			break;
		}
	}
exitloop:
	/*
	 * Keep holding serial_mtx so no further command runs.  Removing the
	 * pid file and socket comes last, it allows the label to be reused.
	 */
	jailfs_cleanup_ns(cmd);
	if (cmd->mountdev) {
		if (cmd->jaildir)
			setup_devfs(cmd, cmd->jaildir, 0);
		else if (cmd->rootdir)
			setup_devfs(cmd, cmd->rootdir, 0);
	}
	remove_pid_and_socket(cmd, cmd->label);
	while (cmd->wait_start && !atomic_load(&StartReported))
		usleep(10000);
	exit(0);
	/* does not return */
}

int
execute_start(command_t *cmd)
{
	struct timespec ts;
	time_t wait_limit;

	clock_gettime(CLOCK_MONOTONIC_FAST, &ts);
	wait_limit = StopActive ? (StopDeadline + 60) : (ts.tv_sec + 60);
	while (RunState == RS_STOPPING1 ||
	       RunState == RS_STOPPING2 ||
	       RunState == RS_STOPPING3) {
		clock_gettime(CLOCK_MONOTONIC_FAST, &ts);
		if (StopActive && StopDeadline + 60 > wait_limit)
			wait_limit = StopDeadline + 60;
		if (ts.tv_sec > wait_limit) {
			fprintf(cmd->fp,
				"svc %s: Giving up waiting for action\n",
				cmd->label);
			fflush(cmd->fp);
			return 1;
		}
		fprintf(cmd->fp,
			"svc %s: Waiting for previous action to complete\n",
			cmd->label);
		fflush(cmd->fp);
		state_wait(1);
	}
	if (RunState == RS_STARTED) {
		fprintf(cmd->fp, "svc %s: Already started pid %d\n",
			cmd->label, DirectPid);
		fflush(cmd->fp);
		return 0;
	}
	if (RunState != RS_STOPPED)
		return 1;

	clock_gettime(CLOCK_MONOTONIC_FAST, &ts);
	if (InitCmd->jailfs_path != NULL && jailfs_has_boundary(InitCmd)) {
		if (jailfs_prepare_run(InitCmd, cmd->fp) != 0 ||
		    InitCmd->jailfs_active == NULL ||
		    strcmp(InitCmd->jailfs_active, InitCmd->jailfs_path) == 0) {
			fflush(cmd->fp);
			setstate_stopped(InitCmd, &ts);
			LastStop = ts.tv_sec;
			return 1;
		}
	}
	if ((DirectPid = fork()) == 0) {
		int sbfd = -1;
		int outfd;

		fflush(InitCmd->fp);
						/* leave stdin /dev/null */
		outfd = (StartPipe[1] >= 0) ? StartPipe[1] :
		    fileno(InitCmd->fp);
		dup2(outfd, 1);			/* setup stdout */
		dup2(outfd, 2);			/* setup stderr */
		closefrom(3);
		restore_signals();

		if (InitCmd->jailfs_active != NULL) {
			if (jailfs_child_enter(InitCmd, &sbfd) != 0) {
				fprintf(stderr,
					"unable to enter jailfs \"%s\": %s\n",
					InitCmd->jailfs_active,
					strerror(errno));
				_exit(99);
			}
			if (InitCmd->jaildir == NULL &&
			    InitCmd->rootdir != NULL &&
			    setup_chroot(InitCmd) != 0)
				_exit(99);
		} else if (InitCmd->jaildir) {	/* legacy jail or chroot */
			if (setup_jail(InitCmd) != 0)
				_exit(99);
		} else if (InitCmd->rootdir) {
			if (setup_chroot(InitCmd) != 0)
				_exit(99);
		}

		if (InitCmd->jail_clean) {
			static char *clean_env[] = { NULL };
			environ = clean_env;
			setenv("PATH", _PATH_DEFPATH, 1);
		}
		if (setup_gid(InitCmd) != 0 || setup_uid(InitCmd) != 0)
			_exit(99);
		if (jailfs_child_finish_sb(sbfd) != 0) {
			fprintf(stderr, "unable to arm jailfs sb: %s\n",
				strerror(errno));
			_exit(99);
		}
		execvp(InitCmd->ext_av[0], InitCmd->ext_av);
		fprintf(stderr, "unable to exec \"%s\": %s\n",
			InitCmd->ext_av[0], strerror(errno));
		_exit(99);
	}
	if (DirectPid >= 0) {
		RunState = RS_STARTED;
		LastStart = ts.tv_sec;
	} else {
		jailfs_abort_run(InitCmd);
		setstate_stopped(InitCmd, &ts);
		LastStop = ts.tv_sec;
		fprintf(cmd->fp, "svc %s: fork failed: %s\n",
			cmd->label, strerror(errno));
		fflush(cmd->fp);
		return 1;
	}
	InitCmd->manual_stop = 0;
	pthread_cond_broadcast(&StateCond);
	fprintf(cmd->fp, "svc %s: Starting pid %d\n", cmd->label, DirectPid);
	fflush(cmd->fp);

	return 0;
}

int
execute_restart(command_t *cmd)
{
	int rc;

	++RestartActive;
	rc = execute_stop(cmd);
	if (rc == 0 && ExitRequested) {
		fprintf(cmd->fp, "svc %s: Exiting, not restarted\n",
			cmd->label);
		rc = 1;
	}
	if (rc == 0)
		rc = execute_start(cmd);
	--RestartActive;
	pthread_cond_broadcast(&StateCond);
	return rc;
}

int
execute_stop(command_t *cmd)
{
	union reaper_info info;
	struct timespec ts;
	int req_kill_all;
	int req_timo;
	int has_live;

	if (cmd->commanded)
		InitCmd->manual_stop = 1;
	if (cmd->commanded && (cmd->restart_some || cmd->restart_all))
		req_kill_all = !cmd->restart_some;
	else
		req_kill_all = !InitCmd->restart_some;
	if (cmd->commanded && cmd->termkill_timo >= 0)
		req_timo = cmd->termkill_timo;
	else
		req_timo = (InitCmd->termkill_timo >= 0) ?
		    InitCmd->termkill_timo : 10;

	fprintf(cmd->fp, "svc %s: Stopping\n", cmd->label);
	fflush(cmd->fp);

	clock_gettime(CLOCK_MONOTONIC_FAST, &ts);
	if (!StopActive) {
		StopActive = 1;
		StopKillAll = req_kill_all;
		StopTimo = req_timo;
		StopDeadline = ts.tv_sec + req_timo;
	} else {
		if (req_kill_all)
			StopKillAll = 1;
		if (req_timo < StopTimo)
			StopTimo = req_timo;
		if (ts.tv_sec + req_timo < StopDeadline)
			StopDeadline = ts.tv_sec + req_timo;
	}

	has_live = (DirectPid > 0);
	if (!has_live && StopKillAll) {
		if ((procctl(P_PID, getpid(), PROC_REAP_STATUS, &info) == 0 &&
		    info.status.pid_head > 0) ||
		    (InitCmd->jailfs_path != NULL &&
		    jailfs_is_populated(InitCmd->jailfs_path) != 0))
			has_live = 1;
	}
	if (!has_live && RunState == RS_STOPPED) {
		StopActive = 0;
		return 0;
	}

	/*
	 * Start the kill chain going so the master loop's wait3 wakes up.
	 */
	if (StopTimo == 0) {
		if (StopKillAll && InitCmd->jailfs_path != NULL)
			jailfs_kill_ns(InitCmd->jailfs_path);
		if (DirectPid > 0)
			kill(DirectPid, SIGKILL);
		else if (StopKillAll &&
		    procctl(P_PID, getpid(), PROC_REAP_STATUS, &info) == 0 &&
		    info.status.pid_head > 0)
			kill(info.status.pid_head, SIGKILL);
	} else if (DirectPid > 0) {
		kill(DirectPid, SIGTERM);
	} else if (StopKillAll) {
		if (procctl(P_PID, getpid(), PROC_REAP_STATUS, &info) == 0 &&
		    info.status.pid_head > 0) {
			kill(info.status.pid_head, SIGTERM);
		}
	}

	LastStop = ts.tv_sec;
	RunState = RS_STOPPING1;
	pthread_cond_broadcast(&StateCond);

	/*
	 * If commanded (verses automatic), we are running remote in our
	 * own thread and we need to wait for the action to complete.
	 */
	if (cmd->commanded) {
		while (RunState == RS_STOPPING1 ||
		       RunState == RS_STOPPING2 ||
		       RunState == RS_STOPPING3) {
			clock_gettime(CLOCK_MONOTONIC_FAST, &ts);
			if (StopTimo == 0 || ts.tv_sec > StopDeadline) {
				if (StopKillAll && InitCmd->jailfs_path != NULL)
					jailfs_kill_ns(InitCmd->jailfs_path);
				if (DirectPid > 0)
					kill(DirectPid, SIGKILL);
				else if (StopKillAll &&
				    procctl(P_PID, getpid(),
				    PROC_REAP_STATUS, &info) == 0 &&
				    info.status.pid_head > 0)
					kill(info.status.pid_head, SIGKILL);
			}
			if (ts.tv_sec > StopDeadline + 60) {
				fprintf(cmd->fp,
					"svc %s: Giving up waiting for stop\n",
					cmd->label);
				fflush(cmd->fp);
				return 1;
			}
			fprintf(cmd->fp,
				"svc %s: Waiting for service to stop\n",
				cmd->label);
			fflush(cmd->fp);
			state_wait(1);
		}
	}

	return 0;
}

int
execute_exit(command_t *cmd)
{
	struct timespec ts;
	time_t wait_limit;
	int rc;

	ExitRequested = 1;
	if (cmd->commanded) {
		InitCmd->restart_some = 0;
		InitCmd->restart_all = 1;	/* kill all children */
		InitCmd->exit_mode = 1;		/* exit after stop */
	} else {
		cmd->exit_mode = 1;
	}
	fprintf(cmd->fp, "svc %s: Stopping and Exiting\n", cmd->label);
	fflush(cmd->fp);
	rc = execute_stop(cmd);
	if (rc != 0 || cmd->commanded == 0)
		return rc;

	/*
	 * Have the master loop clean up.  It exits when done, which closes
	 * the connection and thereby completes the command for the client.
	 */
	pthread_cond_broadcast(&StateCond);
	clock_gettime(CLOCK_MONOTONIC_FAST, &ts);
	wait_limit = ts.tv_sec + 60;
	while (ts.tv_sec <= wait_limit) {
		state_wait(1);
		clock_gettime(CLOCK_MONOTONIC_FAST, &ts);
	}
	fprintf(cmd->fp, "svc %s: Giving up waiting for exit\n", cmd->label);
	return 1;
}

int
execute_list(command_t *cmd)
{
	fprintf(cmd->fp, "%-16s\n", cmd->label);

	return 0;
}

int
execute_status(command_t *cmd)
{
	const char *state;

	switch(RunState) {
	case RS_STOPPED:
		if (InitCmd && InitCmd->exit_mode)
			state = "stopped (exiting)";
		else if (InitCmd && InitCmd->manual_stop)
			state = "stopped (manual)";
		else
			state = "stopped";
		break;
	case RS_STARTED:
		state = "running";
		break;
	case RS_STOPPING1:
	case RS_STOPPING2:
	case RS_STOPPING3:
		state = "killing";
		break;
	default:
		state = "unknown";
		break;
	}

	if (InitCmd && InitCmd->jailfs_active != NULL) {
		int pop = jailfs_is_populated(InitCmd->jailfs_active);
		if (pop < 0) {
			fprintf(cmd->fp, "%-16s %-18s jailfs=%s populated=unknown\n",
				cmd->label, state, InitCmd->jailfs_active);
		} else {
			fprintf(cmd->fp, "%-16s %-18s jailfs=%s populated=%d\n",
				cmd->label, state, InitCmd->jailfs_active, pop);
		}
	} else {
		fprintf(cmd->fp, "%-16s %s\n", cmd->label, state);
	}

	return 0;
}

int
execute_log(command_t *cmd)
{
	int lbsize = (int)sizeof(cmd->logbuf);
	int lbmask = lbsize - 1;
	int windex;
	int n;
	int lastnl;
	int dotstate;
	char buf[LOGCHUNK];

	assert(InitCmd);

	pthread_mutex_unlock(&serial_mtx);
	pthread_mutex_lock(&log_mtx);

	/*
	 * mode 0 - Dump everything then exit
	 * mode 1 - Dump everything then block/loop
	 * mode 2 - Skeep to end then block/loop
	 */
	if (cmd->tail_mode == 2)
		windex = InitCmd->logwindex;
	else
		windex = InitCmd->logwindex - InitCmd->logcount;
	lastnl = 1;
	dotstate = 0;	/* 0=start-of-line 1=middle-of-line 2=dot */

	for (;;) {
		/*
		 * Calculate the amount of data we missed and determine
		 * if some data was lost.
		 */
		n = InitCmd->logwindex - windex;
		if (n < 0 || n > InitCmd->logcount) {
			windex = InitCmd->logwindex - InitCmd->logcount;
			pthread_mutex_unlock(&log_mtx);
			fprintf(cmd->fp, "\n(LOG DATA LOST)\n");
			pthread_mutex_lock(&log_mtx);
			continue;
		}

		/*
		 * Circular buffer and copy size limitations.  If no
		 * data ready, wait for some.
		 */
		if (n > lbsize - (windex & lbmask))
			n = lbsize - (windex & lbmask);
		if (n > LOGCHUNK)
			n = LOGCHUNK;
		if (n == 0) {
			if (cmd->tail_mode == 0)
				break;
			pthread_cond_wait(&InitCmd->logcond, &log_mtx);
			continue;
		}
		bcopy(InitCmd->logbuf + (windex & lbmask), buf, n);

		/*
		 * Dump log output, escape any '.' on a line by itself.
		 */
		pthread_mutex_unlock(&log_mtx);
		n = escapewrite(cmd->fp, buf, n, &dotstate);
		fflush(cmd->fp);
		if (n > 0)
			lastnl = (buf[n-1] == '\n');
		pthread_mutex_lock(&log_mtx);

		if (n < 0)
			break;
		windex += n;
	}
	pthread_mutex_unlock(&log_mtx);
	if (lastnl == 0)
		fprintf(cmd->fp, "\n");
	pthread_mutex_lock(&serial_mtx);
	return 0;
}

/*
 * Change or reopen logfile.
 */
int
execute_logfile(command_t *cmd)
{
	char *logfile;
	int fd;
	int rc;

	assert(InitCmd);

	logfile = cmd->logfile;
	if (cmd->ext_av && cmd->ext_av[0])
		logfile = cmd->ext_av[0];
	if (logfile == NULL)
		logfile = InitCmd->logfile;

	rc = 0;
	if (logfile) {
		if (InitCmd->logfile &&
		    strcmp(InitCmd->logfile, logfile) == 0) {
			fprintf(cmd->fp, "svc %s: Reopen logfile %s\n",
				cmd->label, logfile);
		} else {
			fprintf(cmd->fp, "svc %s: Change logfile to %s\n",
				cmd->label, logfile);
		}
		pthread_mutex_lock(&log_mtx);
		if (InitCmd->logfd >= 0) {
			close(InitCmd->logfd);
			InitCmd->logfd = -1;
		}
		if (strcmp(logfile, "/dev/null") == 0) {
			sreplace(&InitCmd->logfile, logfile);
		} else {
			fd = open(logfile, O_WRONLY|O_CREAT|O_APPEND, 0640);
			if (fd >= 0) {
				InitCmd->logfd = fd;
				sreplace(&InitCmd->logfile, logfile);
			} else {
				fprintf(cmd->fp,
					"svc %s: Unable to open/create "
					"\"%s\": %s\n",
					cmd->label,
					logfile, strerror(errno));
				rc = 1;
			}
		}
		pthread_mutex_unlock(&log_mtx);
	}
	return rc;
}

int
execute_help(command_t *cmd)
{
	fprintf(cmd->fp,
		"svc [options] directive [label [additional_args]]\n"
		"\n"
		"Directives: init start stop stopall restart exit rc\n"
		"            kill list status log logf tailf logfile\n"
		"            help\n"
	);
	return 0;
}

/*
 * Have signal_thread() take the signals of the service demon.  They stay
 * pending until it runs.  A demon does not care whether its caller ignored
 * them, while a service in the foreground is still part of the caller's job.
 */
static void
setup_signals(command_t *cmd)
{
	sigemptyset(&DemonSignals);
	sigaddset(&DemonSignals, SIGTERM);
	sigaddset(&DemonSignals, SIGHUP);
	sigprocmask(SIG_BLOCK, &DemonSignals, &OrigMask);
	sigaction(SIGTERM, NULL, &OrigTerm);
	sigaction(SIGHUP, NULL, &OrigHup);
	if (cmd->foreground == 0) {
		signal(SIGTERM, SIG_DFL);
		signal(SIGHUP, SIG_DFL);
	}
}

static void
restore_signals(void)
{
	sigaction(SIGTERM, &OrigTerm, NULL);
	sigaction(SIGHUP, &OrigHup, NULL);
	sigprocmask(SIG_SETMASK, &OrigMask, NULL);
}

/*
 * SIGTERM is the exit directive and SIGHUP the restart directive.  In the
 * foreground SIGHUP means that the terminal is gone, so exit as well.
 */
static void *
signal_thread(void *arg __unused)
{
	command_t cmd;
	int sig;

	pthread_detach(pthread_self());
	for (;;) {
		if (sigwait(&DemonSignals, &sig) != 0)
			continue;
		pthread_mutex_lock(&serial_mtx);
		bzero(&cmd, sizeof(cmd));
		cmd.commanded = 1;
		cmd.termkill_timo = -1;
		cmd.fp = InitCmd->fp;
		cmd.label = InitCmd->label;
		if (sig == SIGTERM || InitCmd->foreground)
			execute_exit(&cmd);
		else
			execute_restart(&cmd);
		pthread_mutex_unlock(&serial_mtx);
	}
	return (NULL);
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

static void
start_finished(int status)
{
	if (atomic_load(&StartDone) == 0) {
		StartStatus = status;
		atomic_store(&StartDone, 1);
	}
}

/*
 * Copy the output of the start command.  Processes it left behind may keep
 * the pipe open, so the caller is told when the command has exited and what
 * it wrote, at most one pipe full, has been copied.
 */
static void *
start_thread(void *arg)
{
	command_t *cmd = arg;
	struct pollfd pfd;
	char buf[LOGCHUNK];
	unsigned char code;
	ssize_t n;
	size_t late = 0;
	int is_open = 1;
	int is_done;
	int ready;

	pthread_detach(pthread_self());
	pfd.fd = StartPipe[0];
	pfd.events = POLLIN;
	while (is_open || !atomic_load(&StartReported)) {
		is_done = atomic_load(&StartDone);
		ready = 0;
		if (is_open) {
			ready = poll(&pfd, 1,
			    atomic_load(&StartReported) ? INFTIM : 10);
		} else if (!is_done) {
			usleep(10000);
		}
		if (ready > 0) {
			n = read(StartPipe[0], buf, sizeof(buf));
			if (n == 0 || (n < 0 && errno != EINTR))
				is_open = 0;
			if (n > 0) {
				/* The caller may be gone, the log is not. */
				if (StartOutput >= 0)
					(void)write_all(StartOutput, buf, n);
				(void)write_all(cmd->logfds[1], buf, n);
				if (is_done)
					late += n;
			}
			if (is_open && late < START_OUTPUT_MAX)
				continue;
		}
		if (is_done && !atomic_load(&StartReported)) {
			close(StartOutput);
			StartOutput = -1;
			code = (unsigned char)StartStatus;
			(void)write_all(StartNotify, &code, 1);
			close(StartNotify);
			atomic_store(&StartReported, 1);
		}
	}
	close(StartPipe[0]);
	return (NULL);
}

static
void *
logger_thread(void *arg)
{
	command_t *cmd = arg;
	int lbsize = (int)sizeof(cmd->logbuf);
	int lbmask = lbsize - 1;
	int windex;
	int n;

	pthread_detach(pthread_self());
	pthread_mutex_lock(&log_mtx);
	for (;;) {
		/*
		 * slip circular buffer to make room for new data.
		 */
		n = cmd->logcount - (lbsize - LOGCHUNK);
		if (n > 0) {
			cmd->logcount -= n;
			cmd->logwindex += n;
		}
		windex = cmd->logwindex & lbmask;
		n = lbsize - windex;
		if (n > LOGCHUNK)
			n = LOGCHUNK;
		pthread_mutex_unlock(&log_mtx);
		n = read(cmd->logfds[0], cmd->logbuf + windex, n);
		pthread_mutex_lock(&log_mtx);
		if (n > 0) {
			if (cmd->logfd >= 0)
				write(cmd->logfd, cmd->logbuf + windex, n);
			cmd->logcount += n;
			cmd->logwindex += n;
			pthread_cond_signal(&cmd->logcond);
		}
		if (n == 0 || (n < 0 && errno != EINTR))
			break;
	}
	pthread_mutex_unlock(&log_mtx);
	return NULL;
}

static
void
state_cond_init(void)
{
	pthread_condattr_t attr;

	pthread_condattr_init(&attr);
	pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
	pthread_cond_init(&StateCond, &attr);
	pthread_condattr_destroy(&attr);
}

/*
 * Release serial_mtx until the service state changes or the given time has
 * passed.
 */
static
void
state_wait(int seconds)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	ts.tv_sec += seconds;
	pthread_cond_timedwait(&StateCond, &serial_mtx, &ts);
}

/*
 * Put us in the STOPPED state if we are not already there, and
 * handle post-stop options (aka sync).
 */
static
void
setstate_stopped(command_t *cmd, struct timespec *ts)
{
	StopActive = 0;
	if (RunState != RS_STOPPED) {
		RunState = RS_STOPPED;
		LastStop = ts->tv_sec;
		pthread_cond_broadcast(&StateCond);
		if (cmd->sync_mode)	/* support -s option */
			sync();
	}
	jailfs_finish_run(cmd);
}

static
int
setup_gid(command_t *cmd)
{
	int i;

	if (cmd->gid_mode &&
	    setgid(cmd->grent.gr_gid) < 0) {
		fprintf(cmd->fp, "unable to setgid to \"%s\": %s\n",
			cmd->grent.gr_name, strerror(errno));
		return 1;
	}

	/*
	 * -G overrides all group ids.
	 */
	if (cmd->ngroups) {
		if (setgroups(cmd->ngroups, cmd->groups) < 0) {
			fprintf(cmd->fp, "unable to setgroups to (");
			for (i = 0; i < cmd->ngroups; ++i) {
				if (i)
					fprintf(cmd->fp, ", ");
				fprintf(cmd->fp, "%d", cmd->groups[i]);
			}
			fprintf(cmd->fp, "): %s\n", strerror(errno));
			return 1;
		}
	}
	return 0;
}

static
int
setup_uid(command_t *cmd)
{
	if (cmd->uid_mode &&
	    cmd->gid_mode == 0 &&
	    cmd->ngroups == 0 &&
	    setgid(cmd->pwent.pw_gid) < 0) {
		fprintf(cmd->fp, "unable to setgid for user \"%s\": %s\n",
			cmd->pwent.pw_name,
			strerror(errno));
		return 1;
	}
	if (cmd->uid_mode &&
	    setuid(cmd->pwent.pw_uid) < 0) {
		fprintf(cmd->fp, "unable to setuid for user \"%s\": %s\n",
			cmd->pwent.pw_name,
			strerror(errno));
		return 1;
	}
	return 0;
}

static
int
setup_jail(command_t *cmd)
{
	struct jail info;
	char hostbuf[256];

	if (gethostname(hostbuf, sizeof(hostbuf) - 1) < 0) {
		fprintf(cmd->fp, "gethostname() failed: %s\n", strerror(errno));
		return 1;
	}
	/* make sure it is zero terminated */
	hostbuf[sizeof(hostbuf) -1] = 0;

	bzero(&info, sizeof(info));
	info.version = 1;
	info.path = cmd->jaildir;
	info.hostname = hostbuf;
	/* info.n_ips, sockaddr_storage ips[] */

	if (jail(&info) < 0) {
		fprintf(cmd->fp, "unable to create jail \"%s\": %s\n",
			cmd->rootdir,
			strerror(errno));
		return 1;
	}
	return 0;
}

static
int
setup_chroot(command_t *cmd)
{
	if (chroot(cmd->rootdir) < 0) {
		fprintf(cmd->fp, "unable to chroot to \"%s\": %s\n",
			cmd->rootdir,
			strerror(errno));
		return 1;
	}
	return 0;
}

static
int
setup_devfs(command_t *cmd, const char *dir, int domount)
{
	struct devfs_mount_info info;
	struct statfs fs;
	int rc = 0;
	char *path;

	bzero(&info, sizeof(info));
	info.flags = 0;
	asprintf(&path, "%s/dev", dir);

	if (domount) {
		if (statfs(path, &fs) == 0 &&
		    strcmp(fs.f_fstypename, "devfs") == 0) {
			fprintf(cmd->fp, "devfs already mounted\n");
		} else
		if (mount("devfs", path, MNT_NOEXEC|MNT_NOSUID, &info) < 0) {
			fprintf(cmd->fp, "cannot mount devfs on %s: %s\n",
				path, strerror(errno));
			rc = 1;
		}
	} else {
		if (statfs(path, &fs) < 0 ||
		    strcmp(fs.f_fstypename, "devfs") != 0) {
			fprintf(cmd->fp, "devfs already unmounted\n");
		} else
		if (unmount(path, 0) < 0) {
			fprintf(cmd->fp, "cannot unmount devfs from %s: %s\n",
				path, strerror(errno));
			rc = 1;
		}
	}
	free(path);
	return rc;
}

/*
 * Escape writes.  A '.' on a line by itself must be escaped to '..'.
 */
static
int
escapewrite(FILE *fp, char *buf, int n, int *statep)
{
	int b;
	int i;
	int r;
	char c;

	b = 0;
	r = 0;
	i = 0;
	while (i < n) {
		for (i = b; i < n; ++i) {
			c = buf[i];

			switch(*statep) {
			case 0:
				/*
				 * beginning of line
				 */
				if (c == '.')
					*statep = 2;
				else if (c != '\n')
					*statep = 1;
				break;
			case 1:
				/*
				 * middle of line
				 */
				if (c == '\n')
					*statep = 0;
				break;
			case 2:
				/*
				 * dot was output at beginning of line
				 */
				if (c == '\n')
					*statep = 3;
				else
					*statep = 1;
				break;
			default:
				break;
			}
			if (*statep == 3)	/* flush with escape */
				break;
		}
		if (i != b) {
			n = fwrite(buf, 1, i - b, fp);
			if (n > 0)
				r += n;
			if (n < 0)
				r = -1;
		}
		if (*statep == 3) {		/* added escape */
			n = fwrite(".", 1, 1, fp);
			/* escapes not counted in r */
			*statep = 1;
			if (n < 0)
				r = -1;
		}
		if (r < 0)
			break;
	}
	return r;
}
