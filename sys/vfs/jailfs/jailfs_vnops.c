/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * DragonFly jailfs: vnode operations.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/vnode.h>

#include "jailfs.h"

static int
jailfs_vop_reclaim(struct vop_reclaim_args *ap)
{
	ap->a_vp->v_data = NULL;
	return (0);
}

struct vop_ops jailfs_vnode_vops = {
	.vop_default =		vop_defaultop,
	.vop_close =		vop_stdclose,
	.vop_open =		vop_stdopen,
	.vop_pathconf =		vop_stdpathconf,
	.vop_reclaim =		jailfs_vop_reclaim,
};
