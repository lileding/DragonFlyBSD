/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * stage4_setuserctx: helper to exercise libutil setusercontext() jailfs
 * session integration across default, login.conf override, and chroot cases.
 */
#include <sys/types.h>

#include <err.h>
#include <login_cap.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void
usage(void)
{
	fprintf(stderr,
	    "usage: stage4_setuserctx [-c chrootdir] <user> <cap|-> <cmd> [args...]\n");
	exit(2);
}

int
main(int argc, char **argv)
{
	struct passwd *pwd;
	login_cap_t custom_lc, *lc = NULL;
	const char *chrootdir = NULL;
	const char *user, *capstr;
	int ch;

	while ((ch = getopt(argc, argv, "+c:")) != -1) {
		switch (ch) {
		case 'c':
			chrootdir = optarg;
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;
	if (argc < 3)
		usage();

	user = argv[0];
	capstr = argv[1];
	argv += 2;

	pwd = getpwnam(user);
	if (pwd == NULL)
		errx(1, "unknown user: %s", user);

	if (strcmp(capstr, "-") != 0) {
		memset(&custom_lc, 0, sizeof(custom_lc));
		custom_lc.lc_class = strdup("stage4test");
		custom_lc.lc_cap = strdup(capstr);
		if (custom_lc.lc_class == NULL || custom_lc.lc_cap == NULL)
			err(1, "strdup");
		lc = &custom_lc;
	}

	if (chrootdir != NULL) {
		if (chroot(chrootdir) != 0)
			err(1, "chroot(%s)", chrootdir);
		if (chdir("/") != 0)
			err(1, "chdir(/)");
	}

	if (setusercontext(lc, pwd, pwd->pw_uid,
	    LOGIN_SETGROUP | LOGIN_SETUSER) != 0)
		err(1, "setusercontext");

	execvp(argv[0], argv);
	err(127, "execvp(%s)", argv[0]);
}
