/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * VMM runtime-private declarations.
 */
#ifndef VMM_INTERNAL_H
#define VMM_INTERNAL_H

#include <sys/malloc.h>
#include <sys/thread.h>

#include "nvmm.h"
#include "nvmm_internal.h"

int vmm_machine_configure_irqchip(struct nvmm_machine *, uint64_t);
bool vmm_irqchip_reserved(bool, uint64_t, uint64_t);
bool vmm_irqchip_handles(const struct nvmm_vcpu_exit *);
void vmm_machine_destroy_irqchip(struct nvmm_machine *);
int vmm_machine_pc_irq(struct nvmm_machine *, uint32_t, uint32_t);
int vmm_vcpu_run_irqchip(struct nvmm_cpu *, struct nvmm_vcpu_exit *);
int vmm_vcpu_irqchip_io(struct nvmm_cpu *, struct nvmm_vcpu_exit *);
int vmm_machine_send_msi(struct nvmm_machine *, uint64_t, uint32_t);
void vmm_vcpu_init(struct nvmm_machine *, struct nvmm_cpu *);
void vmm_vcpu_pull_state(struct nvmm_cpu *, uint64_t);
void vmm_vcpu_push_state(struct nvmm_cpu *, uint64_t);
void vmm_vcpu_interrupt(struct nvmm_cpu *);

#endif /* VMM_INTERNAL_H */
