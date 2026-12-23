/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * mount_jailfs(8): mount a view of the kernel jailns management tree.
 */
#include <sys/param.h>
#include <sys/mount.h>

#include <vfs/jailfs/jailfs.h>

#include <err.h>
#include <mntopts.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sysexits.h>
#include <unistd.h>

static struct mntopt mopts[] = {
	MOPT_STDOPTS,
	MOPT_NULL
};

static void	usage(void) __dead2;

int
main(int argc, char **argv)
{
	struct jailfs_mount_info info;
	struct vfsconf vfc;
	char mntpath[MAXPATHLEN];
	const char *source;
	int ch, mntflags, error;

	mntflags = 0;
	while ((ch = getopt(argc, argv, "o:")) != -1) {
		switch (ch) {
		case 'o':
			getmntopts(optarg, mopts, &mntflags, 0);
			break;
		case '?':
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;

	if (argc != 2)
		usage();

	source = argv[0];
	/* Accept what the kernel reports as the source. */
	if (strcmp(source, "jailfs") == 0)
		source = "/";
	else if (strncmp(source, "jailfs:", 7) == 0)
		source += 7;
	if (source[0] != '/')
		errx(EX_USAGE, "source namespace path must be absolute: %s",
		    source);

	error = getvfsbyname("jailfs", &vfc);
	if (error && vfsisloadable("jailfs")) {
		if (vfsload("jailfs"))
			err(EX_OSERR, "vfsload(jailfs)");
		endvfsent();
		error = getvfsbyname("jailfs", &vfc);
	}
	if (error)
		errx(EX_OSERR, "jailfs filesystem not available");

	checkpath(argv[1], mntpath);

	bzero(&info, sizeof(info));
	info.source = source;
	if (mount(vfc.vfc_name, mntpath, mntflags, &info) != 0)
		err(EX_OSERR, "%s on %s", source, mntpath);
	return (0);
}

static void
usage(void)
{
	fprintf(stderr, "usage: mount_jailfs [-o options] source mount_point\n");
	exit(EX_USAGE);
}
