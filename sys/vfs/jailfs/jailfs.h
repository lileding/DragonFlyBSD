/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * DragonFly jailfs: shared mount arguments and kernel declarations.
 */
#ifndef _VFS_JAILFS_JAILFS_H_
#define _VFS_JAILFS_JAILFS_H_

#include <sys/types.h>

/*
 * Mount arguments passed from mount_jailfs(8) to mount(2).
 * source names an absolute path in the kernel jailns tree (e.g. "/" or
 * "/desktop").  NULL mount data defaults to "/".
 */
struct jailfs_mount_info {
	const char	*source;
};

#ifdef _KERNEL
#include <sys/malloc.h>
struct mount;
struct vnode;
struct vop_ops;
struct jailfs_mount {
	struct mount	*mount;
	struct vnode	*root_vnode;
};
MALLOC_DECLARE(M_JAILFS);
extern struct vop_ops jailfs_vnode_vops;
#endif /* _KERNEL */
#endif /* _VFS_JAILFS_JAILFS_H_ */
