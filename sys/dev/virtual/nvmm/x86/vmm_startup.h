/*-
 * SPDX-License-Identifier: BSD-2-Clause
 */
#ifndef VMM_STARTUP_H
#define VMM_STARTUP_H

#include <sys/types.h>

void vmm_vcpu_event_result(struct nvmm_cpu *, bool reinjected);

void vmm_vcpu_send_init(struct nvmm_cpu *);
void vmm_vcpu_send_sipi(struct nvmm_cpu *, uint8_t);
int vmm_vcpu_prepare(struct nvmm_cpu *);

#endif /* VMM_STARTUP_H */
