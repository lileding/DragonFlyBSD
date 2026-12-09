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

#ifndef _VIRTIO_FS_H_
#define _VIRTIO_FS_H_

#include <sys/types.h>

#define VIRTIO_FS_TAG_LEN	36

struct virtio_fs_config {
	char		tag[VIRTIO_FS_TAG_LEN];
	uint32_t	num_request_queues;
} __packed;

struct virtiofs_mount_args {
	const char	*tag;
	int		 flags;
};

#ifdef _KERNEL

#include <vfs/fuse/fuse.h>

#define VTFS_MAX_SEGS		64

struct vtfs_softc;

extern const struct fuse_transport_ops vtfs_transport_ops;

int	 vtfs_acquire(const char *tag, struct vtfs_softc **scp);
void	 vtfs_release(struct vtfs_softc *sc);

void	 vtfs_abi_translate_req(struct fuse_ipc *fip);
size_t	 vtfs_abi_reply_maxlen(const struct fuse_ipc *fip);
int32_t	 vtfs_abi_translate_error(int32_t err);

#endif /* _KERNEL */

#endif /* _VIRTIO_FS_H_ */
