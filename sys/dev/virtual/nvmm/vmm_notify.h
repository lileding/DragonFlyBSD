/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef VMM_NOTIFY_H
#define VMM_NOTIFY_H

#include "nvmm_ioctl.h"

struct nvmm_owner;
struct vnode;
struct nvmm_machine;
struct nvmm_cpu;

int vmm_notify_ctl(struct nvmm_machine *, int, const struct nvmm_ctl_ioevent *);
bool vmm_notify_ioevent(struct nvmm_machine *, struct nvmm_cpu *,
    const struct nvmm_vcpu_exit *);
bool vmm_notify_conflicts(struct nvmm_machine *);
void vmm_notify_clear(struct nvmm_machine *);

int vmm_notify_create(struct nvmm_owner *, struct vnode *,
    const struct nvmm_ioc_ctl *);
void vmm_owner_drop(struct nvmm_owner *);

#endif
