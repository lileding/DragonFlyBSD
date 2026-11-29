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
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/fcntl.h>

#include <dev/virtual/virtio/fs/virtio_fs.h>

/*
 * Linux x86_64 open(2) flags used on the VirtIO-FS wire protocol.
 */
#define LINUX_O_ACCMODE		00000003
#define LINUX_O_CREAT		00000100
#define LINUX_O_EXCL		00000200
#define LINUX_O_TRUNC		00001000
#define LINUX_O_APPEND		00002000
#define LINUX_O_NONBLOCK	00004000
#define LINUX_O_DSYNC		00010000
#define LINUX_O_DIRECT		00040000
#define LINUX_O_DIRECTORY	00200000
#define LINUX_O_NOFOLLOW	00400000
#define LINUX_O_SYNC		04010000

int
vtfs_linux_to_dfly_errno(int err)
{
	if (err <= 0)
		return (0);
	if (err >= 1 && err <= 34) {
		if (err == 11)
			return (EAGAIN);
		return (err);
	}

	switch (err) {
	case 35:
		return (EDEADLK);
	case 36:
		return (ENAMETOOLONG);
	case 37:
		return (ENOLCK);
	case 38:
		return (ENOSYS);
	case 39:
		return (ENOTEMPTY);
	case 40:
		return (ELOOP);
	case 42:
		return (ENOMSG);
	case 43:
		return (EIDRM);
	case 61:
		return (ENOATTR);
	case 71:
		return (EPROTO);
	case 72:
		return (EMULTIHOP);
	case 74:
		return (EBADMSG);
	case 75:
		return (EOVERFLOW);
	case 84:
		return (EILSEQ);
	case 90:
		return (EMSGSIZE);
	case 95:
		return (EOPNOTSUPP);
	case 110:
		return (ETIMEDOUT);
	case 116:
		return (ESTALE);
	case 122:
		return (EDQUOT);
	case 125:
		return (ECANCELED);
	case 130:
		return (EOWNERDEAD);
	case 131:
		return (ENOTRECOVERABLE);
	default:
		return (EIO);
	}
}

uint32_t
vtfs_dfly_to_linux_oflags(uint32_t dflags)
{
	uint32_t lflags = dflags & O_ACCMODE;

	if (dflags & O_CREAT)
		lflags |= LINUX_O_CREAT;
	if (dflags & O_EXCL)
		lflags |= LINUX_O_EXCL;
	if (dflags & O_TRUNC)
		lflags |= LINUX_O_TRUNC;
	if (dflags & O_APPEND)
		lflags |= LINUX_O_APPEND;
	if (dflags & O_NONBLOCK)
		lflags |= LINUX_O_NONBLOCK;
	if (dflags & O_SYNC)
		lflags |= LINUX_O_SYNC;
	if (dflags & O_DIRECT)
		lflags |= LINUX_O_DIRECT;
	if (dflags & O_DIRECTORY)
		lflags |= LINUX_O_DIRECTORY;
	if (dflags & O_NOFOLLOW)
		lflags |= LINUX_O_NOFOLLOW;

	return (lflags);
}

size_t
vtfs_reply_maxlen(const struct fuse_in_header *ihd)
{
	size_t hdr = sizeof(struct fuse_out_header);

	switch (ihd->opcode) {
	case FUSE_LOOKUP:
	case FUSE_SYMLINK:
	case FUSE_MKNOD:
	case FUSE_MKDIR:
	case FUSE_LINK:
		return (hdr + sizeof(struct fuse_entry_out));
	case FUSE_FORGET:
	case FUSE_BATCH_FORGET:
	case FUSE_INTERRUPT:
		return (0);
	case FUSE_GETATTR:
	case FUSE_SETATTR:
		return (hdr + sizeof(struct fuse_attr_out));
	case FUSE_READLINK:
		return (hdr + PAGE_SIZE);
	case FUSE_OPEN:
	case FUSE_OPENDIR:
		return (hdr + sizeof(struct fuse_open_out));
	case FUSE_READ:
	case FUSE_READDIR: {
		const struct fuse_read_in *fri =
		    (const struct fuse_read_in *)(ihd + 1);
		return (hdr + fri->size);
	}
	case FUSE_WRITE:
		return (hdr + sizeof(struct fuse_write_out));
	case FUSE_STATFS:
		return (hdr + sizeof(struct fuse_statfs_out));
	case FUSE_GETXATTR:
	case FUSE_LISTXATTR: {
		const struct fuse_getxattr_in *fgi =
		    (const struct fuse_getxattr_in *)(ihd + 1);
		return (hdr + (fgi->size ? fgi->size :
		    sizeof(struct fuse_getxattr_out)));
	}
	case FUSE_INIT:
		return (hdr + sizeof(struct fuse_init_out));
	case FUSE_CREATE:
		return (hdr + sizeof(struct fuse_entry_out) +
		    sizeof(struct fuse_open_out));
	case FUSE_UNLINK:
	case FUSE_RMDIR:
	case FUSE_RENAME:
	case FUSE_RELEASE:
	case FUSE_FSYNC:
	case FUSE_SETXATTR:
	case FUSE_REMOVEXATTR:
	case FUSE_FLUSH:
	case FUSE_RELEASEDIR:
	case FUSE_FSYNCDIR:
	case FUSE_ACCESS:
	case FUSE_DESTROY:
	default:
		return (hdr);
	}
}
