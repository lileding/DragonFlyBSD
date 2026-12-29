/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Private x86 PIC support for the VMM core.
 */
#ifndef VMM_PIC_H
#define VMM_PIC_H

#include <sys/types.h>

struct nvmm_vcpu_state;
struct nvmm_x86_exit_io;
struct nvmm_machine;
struct vmm_pic;

struct vmm_pic *vmm_pic_alloc(void);
void vmm_pic_reset(struct vmm_pic *);
void vmm_pic_free(struct vmm_pic *);
void vmm_pic_destroy(struct nvmm_machine *);
/* Caller holds machine->token. */
int vmm_pic_set_irq_machine_locked(struct nvmm_machine *, uint32_t, bool,
	int *);
/* Caller holds machine->token; inspect the current PIC output. */
int vmm_pic_peek_locked(struct nvmm_machine *, uint8_t *);
/* Caller holds machine->token; acknowledge the current PIC output. */
int vmm_pic_accept_locked(struct nvmm_machine *, uint8_t *);
int vmm_pic_io(struct nvmm_machine *, struct nvmm_vcpu_state *,
	const struct nvmm_x86_exit_io *);

#endif /* VMM_PIC_H */
