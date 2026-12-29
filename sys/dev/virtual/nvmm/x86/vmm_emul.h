/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Private x86 memory-instruction emulation for VMM MMIO exits.
 */
#ifndef VMM_EMUL_H
#define VMM_EMUL_H

#include <dev/virtual/nvmm/nvmm.h>
#include <sys/types.h>

struct nvmm_cpu;
struct nvmm_machine;

int vmm_emul_memory(struct nvmm_cpu *, struct nvmm_vcpu_exit *);

/* Decode one scalar store without modifying guest state. */
bool vmm_decode_store(struct nvmm_machine *, struct nvmm_vcpu_state *,
    const struct nvmm_vcpu_exit *, uint32_t *, uint64_t *, uint64_t *);

/* Returns the contiguous executable prefix at the guest linear address. */
size_t vmm_fetch_instruction(struct nvmm_machine *,
    const struct nvmm_vcpu_state *, uint64_t gva, uint8_t *, size_t);

#endif /* VMM_EMUL_H */
