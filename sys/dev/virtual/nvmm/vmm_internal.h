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

void vmm_vcpu_init(struct nvmm_machine *, struct nvmm_cpu *);
void vmm_vcpu_pull_state(struct nvmm_cpu *, uint64_t);
void vmm_vcpu_push_state(struct nvmm_cpu *, uint64_t);
void vmm_vcpu_interrupt(struct nvmm_cpu *);

#endif /* VMM_INTERNAL_H */
