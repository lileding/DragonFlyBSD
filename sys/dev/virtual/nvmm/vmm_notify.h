/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef VMM_NOTIFY_H
#define VMM_NOTIFY_H

#include "nvmm_ioctl.h"

struct nvmm_owner;
struct vnode;
struct nvmm_machine;
struct nvmm_cpu;

/* All requests start with machid; both binding types have fd next. */
union vmm_notify_request {
	nvmm_machid_t machid;
	struct nvmm_ctl_irq_line line;
	struct nvmm_ctl_signal_msi msi;
	struct nvmm_ctl_ioevent io;
	struct nvmm_ctl_irq irq;
};

int vmm_notify_create(struct nvmm_owner *, struct vnode *,
    const struct nvmm_ioc_ctl *);
bool vmm_notify_ioevent(struct nvmm_machine *, struct nvmm_cpu *,
    const struct nvmm_vcpu_exit *);
int vmm_notify_ctl(struct nvmm_machine *, int,
    const union vmm_notify_request *);
bool vmm_notify_conflicts(struct nvmm_machine *);
void vmm_notify_clear(struct nvmm_machine *);
void vmm_owner_drop(struct nvmm_owner *);

#endif
