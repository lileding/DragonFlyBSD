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
#include <sys/limits.h>

#include <dev/virtual/virtio/fs/virtio_fs.h>

/*
 * Linux x86_64 open(2) flags used on the VirtIO-FS wire protocol.
 */
#define LINUX_O_CREAT		00000100
#define LINUX_O_EXCL		00000200
#define LINUX_O_TRUNC		00001000
#define LINUX_O_APPEND		00002000
#define LINUX_O_NONBLOCK	00004000
#define LINUX_O_DIRECT		00040000
#define LINUX_O_DIRECTORY	00200000
#define LINUX_O_NOFOLLOW	00400000
#define LINUX_O_SYNC		04010000

struct vtfs_errno_entry {
	uint16_t linux_err;
	uint16_t dfly_err;
};

static const struct vtfs_errno_entry vtfs_errno_map[] = {
	{  35, EDEADLK },		/* LINUX_EDEADLK */
	{  36, ENAMETOOLONG },		/* LINUX_ENAMETOOLONG */
	{  37, ENOLCK },		/* LINUX_ENOLCK */
	{  38, ENOSYS },		/* LINUX_ENOSYS */
	{  39, ENOTEMPTY },		/* LINUX_ENOTEMPTY */
	{  40, ELOOP },			/* LINUX_ELOOP */
	{  42, ENOMSG },		/* LINUX_ENOMSG */
	{  43, EIDRM },			/* LINUX_EIDRM */
	{  61, ENOATTR },		/* LINUX_ENODATA */
	{  66, EREMOTE },		/* LINUX_EREMOTE */
	{  67, ENOLINK },		/* LINUX_ENOLINK */
	{  71, EPROTO },		/* LINUX_EPROTO */
	{  72, EMULTIHOP },		/* LINUX_EMULTIHOP */
	{  74, EBADMSG },		/* LINUX_EBADMSG */
	{  75, EOVERFLOW },		/* LINUX_EOVERFLOW */
	{  84, EILSEQ },		/* LINUX_EILSEQ */
	{  90, EMSGSIZE },		/* LINUX_EMSGSIZE */
	{  95, EOPNOTSUPP },		/* LINUX_EOPNOTSUPP */
	{ 104, ECONNRESET },		/* LINUX_ECONNRESET */
	{ 107, ENOTCONN },		/* LINUX_ENOTCONN */
	{ 110, ETIMEDOUT },		/* LINUX_ETIMEDOUT */
	{ 111, ECONNREFUSED },		/* LINUX_ECONNREFUSED */
	{ 116, ESTALE },		/* LINUX_ESTALE */
	{ 122, EDQUOT },		/* LINUX_EDQUOT */
	{ 123, ENOMEDIUM },		/* LINUX_ENOMEDIUM */
	{ 125, ECANCELED },		/* LINUX_ECANCELED */
	{ 130, EOWNERDEAD },		/* LINUX_EOWNERDEAD */
	{ 131, ENOTRECOVERABLE },	/* LINUX_ENOTRECOVERABLE */
};

static int
vtfs_linux_to_dfly_errno(int err)
{
	size_t i;

	if (err <= 0)
		return (0);
	if (err <= 34)
		return (err == 11 ? EAGAIN : err);

	for (i = 0; i < nitems(vtfs_errno_map); i++) {
		if (vtfs_errno_map[i].linux_err == err)
			return (vtfs_errno_map[i].dfly_err);
	}
	return (EIO);
}

int32_t
vtfs_abi_translate_error(int32_t err)
{
	if (err < 0) {
		uint32_t uerr = -(uint32_t)err;
		return (-vtfs_linux_to_dfly_errno(
		    uerr > INT_MAX ? INT_MAX : (int)uerr));
	}
	if (err > 0)
		return (vtfs_linux_to_dfly_errno(err));
	return (0);
}

static uint32_t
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

void
vtfs_abi_translate_req(struct fuse_ipc *fip)
{
	struct fuse_in_header *ihd = fuse_in(fip);

	switch (ihd->opcode) {
	case FUSE_OPEN:
	case FUSE_OPENDIR:
		if (fuse_in_data_size(fip) >= sizeof(struct fuse_open_in)) {
			struct fuse_open_in *foi = fuse_in_data(fip);
			foi->flags = vtfs_dfly_to_linux_oflags(foi->flags);
		}
		break;
	case FUSE_CREATE:
		if (fuse_in_data_size(fip) >= sizeof(struct fuse_create_in)) {
			struct fuse_create_in *fci = fuse_in_data(fip);
			fci->flags = vtfs_dfly_to_linux_oflags(fci->flags);
		}
		break;
	default:
		break;
	}
}

size_t
vtfs_abi_reply_maxlen(const struct fuse_ipc *fip)
{
	const struct fuse_in_header *ihd = fip->request.buf;
	size_t hdr = sizeof(struct fuse_out_header);
	size_t in_data_len = fip->request.len > sizeof(*ihd) ?
	    fip->request.len - sizeof(*ihd) : 0;

	switch (ihd->opcode) {
	case FUSE_LOOKUP:
	case FUSE_SYMLINK:
	case FUSE_MKNOD:
	case FUSE_MKDIR:
	case FUSE_LINK:
		return (hdr + sizeof(struct fuse_entry_out));
	case FUSE_GETATTR:
	case FUSE_SETATTR:
		return (hdr + sizeof(struct fuse_attr_out));
	case FUSE_READLINK:
		return (hdr + PAGE_SIZE);
	case FUSE_OPEN:
	case FUSE_OPENDIR:
		return (hdr + sizeof(struct fuse_open_out));
	case FUSE_READ:
	case FUSE_READDIR:
		if (in_data_len >= sizeof(struct fuse_read_in)) {
			const struct fuse_read_in *fri =
			    (const struct fuse_read_in *)(ihd + 1);
			return (hdr + fri->size);
		}
		return (hdr);
	case FUSE_WRITE:
		return (hdr + sizeof(struct fuse_write_out));
	case FUSE_STATFS:
		return (hdr + sizeof(struct fuse_statfs_out));
	case FUSE_GETXATTR:
	case FUSE_LISTXATTR:
		if (in_data_len >= sizeof(struct fuse_getxattr_in)) {
			const struct fuse_getxattr_in *fgi =
			    (const struct fuse_getxattr_in *)(ihd + 1);
			return (hdr + (fgi->size ? fgi->size :
			    sizeof(struct fuse_getxattr_out)));
		}
		return (hdr);
	case FUSE_INIT:
		return (hdr + sizeof(struct fuse_init_out));
	case FUSE_CREATE:
		return (hdr + sizeof(struct fuse_entry_out) +
		    sizeof(struct fuse_open_out));
	default:
		return (hdr);
	}
}
