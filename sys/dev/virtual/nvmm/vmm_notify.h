/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef VMM_NOTIFY_H
#define VMM_NOTIFY_H

#include "nvmm_ioctl.h"

struct nvmm_owner;
struct vnode;

int vmm_notify_create(struct nvmm_owner *, struct vnode *,
    const struct nvmm_ioc_ctl *);
void vmm_owner_drop(struct nvmm_owner *);

#endif
