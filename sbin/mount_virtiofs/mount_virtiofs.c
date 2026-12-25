/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include <sys/param.h>
#include <sys/mount.h>
#include <dev/virtual/virtio/fs/virtio_fs.h>

#include <err.h>
#include <mntopts.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static struct mntopt mopts[] = {
	MOPT_STDOPTS,
	MOPT_UPDATE,
	MOPT_FORCE,
	MOPT_NULL
};

static void
usage(void)
{
	fprintf(stderr, "usage: mount_virtiofs [-o options] tag mountpoint\n");
	exit(1);
}

int
main(int argc, char **argv)
{
	struct virtiofs_mount_args args;
	struct vfsconf vfc;
	char mntpath[MAXPATHLEN];
	int c, error, mntflags = 0;

	memset(&args, 0, sizeof(args));
	while ((c = getopt(argc, argv, "ho:")) != -1) {
		switch (c) {
		case 'o':
			getmntopts(optarg, mopts, &mntflags, &args.flags);
			break;
		case 'h':
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;

	if (argc != 2)
		usage();

	args.tag = argv[0];
	checkpath(argv[1], mntpath);

	error = getvfsbyname("virtiofs", &vfc);
	if (error && vfsisloadable("virtio_fs")) {
		if (vfsload("virtio_fs"))
			err(1, "vfsload(virtio_fs)");
		endvfsent();
		error = getvfsbyname("virtiofs", &vfc);
	}
	if (error)
		errx(1, "virtiofs filesystem not available");

	if (mount(vfc.vfc_name, mntpath, mntflags, &args) == -1)
		err(1, "mount");

	return (0);
}
