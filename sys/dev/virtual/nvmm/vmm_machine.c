/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * VMM core machine model.
 */
#include <sys/errno.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/systm.h>

#include <vm/pmap.h>
#include <vm/vm_map.h>

#include "vmm_internal.h"
#ifdef __x86_64__
#include "x86/vmm_interrupt.h"
#include "x86/vmm_pic.h"
#endif

#define IOAPIC_GPA	0xfec00000ULL
#define LAPIC_GPA	0xfee00000ULL

bool
vmm_irqchip_reserved(bool pio, uint64_t start, uint64_t end)
{
	if (pio)
		return (start < 0x22 && end > 0x20) ||
		    (start < 0xa2 && end > 0xa0) ||
		    (start < 0x4d2 && end > 0x4d0);
	return (start < IOAPIC_GPA + PAGE_SIZE && end > IOAPIC_GPA) ||
	    (start < LAPIC_GPA + PAGE_SIZE && end > LAPIC_GPA);
}

bool
vmm_irqchip_handles(const struct nvmm_vcpu_exit *exit)
{
	uint64_t addr;

	switch (exit->reason) {
	case NVMM_VCPU_EXIT_IO:
		addr = exit->u.io.port;
		return vmm_irqchip_reserved(true, addr, addr + 1);
	case NVMM_VCPU_EXIT_MEMORY:
		addr = exit->u.mem.gpa;
		return vmm_irqchip_reserved(false, addr, addr + 1);
	default:
		return false;
	}
}

/* The NVMM machine writer excludes RUN, CTL and changes to the GPA map. */
int
vmm_machine_configure_irqchip(struct nvmm_machine *m, uint64_t op)
{
	vm_map_t map = &m->vm->vm_map;
	struct vmm_pic *pic;
	int error;

	if (op == NVMM_MACH_CONF_IRQCHIP_RESET) {
		if (m->irqchip == NULL)
			return ENOTSUP;
		for (unsigned i = 0; i < NVMM_MAX_VCPUS; ++i) {
			struct nvmm_cpu *vcpu = &m->cpus[i];

			if (!vcpu->present)
				continue;
			m->irqchip->vcpu_reset(vcpu);
			nvmm_impl->vcpu_reset_intr(vcpu);
			vcpu->init_pending = 0;
			vcpu->sipi_pending = 0;
			vcpu->wait_sipi = i != 0;
			vcpu->halted = false;
			vcpu->wake_pending = 0;
			vcpu->comm->event_commit = false;
			bzero(&vcpu->comm->state.intr, sizeof(vcpu->comm->state.intr));
			vcpu->comm->state.crs[NVMM_X64_CR_CR8] = 0;
		}
		m->irqchip->machine_reset(m);
		vmm_pic_reset(m->pic);
		return 0;
	}
	if (m->irqchip != NULL)
		return EALREADY;
	if (m->ncpus != 0 ||
	    vm_map_check_protection(map, IOAPIC_GPA, IOAPIC_GPA + PAGE_SIZE,
	    VM_PROT_NONE, FALSE) ||
	    vm_map_check_protection(map, LAPIC_GPA, LAPIC_GPA + PAGE_SIZE,
	    VM_PROT_NONE, FALSE))
		return EBUSY;

	pic = vmm_pic_alloc();
	if (pic == NULL)
		return ENOMEM;
	error = vmm_softirq_ops.machine_create(m);
	if (error) {
		vmm_pic_free(pic);
		return error;
	}
	m->pic = pic;
	m->irqchip = &vmm_softirq_ops;
	return 0;
}

void
vmm_machine_destroy_irqchip(struct nvmm_machine *machine)
{
	vmm_pic_destroy(machine);
	if (machine->irqchip != NULL)
		machine->irqchip->machine_destroy(machine);
	machine->irqchip = NULL;
}

int
vmm_machine_send_msi(struct nvmm_machine *machine, uint64_t address,
    uint32_t data)
{
	int error;

	lwkt_gettoken(&machine->token);
	if (machine->irqchip == NULL) {
		lwkt_reltoken(&machine->token);
		return ENOTSUP;
	}
	error = machine->irqchip->irq_raise_msi(machine, address, data);
	lwkt_reltoken(&machine->token);
	return error;
}

int
vmm_machine_pc_irq(struct nvmm_machine *machine, uint32_t irq, uint32_t level)
{
	uint32_t pin;
	int error;

	/* PC timer: input 0 on the PIC, pin 2 on the IOAPIC. */
	if (irq == 2 || irq >= 24 || level > 1)
		return EINVAL;
	pin = irq == 0 ? 2 : irq;
	lwkt_gettoken(&machine->token);
	if (machine->irqchip == NULL) {
		lwkt_reltoken(&machine->token);
		return ENOTSUP;
	}
	error = machine->irqchip->irq_set(machine, pin, level);
	if (error == 0 && irq < 16) {
		int vector;

		/* ISA lines feed both IOAPIC and 8259 PIC, like a physical PC. */
		error = vmm_pic_set_irq_machine_locked(machine, irq, level,
		    &vector);
		if (error == 0 && vector >= 0)
			error = machine->irqchip->irq_raise_legacy(machine,
			    (uint8_t)vector);
	}
	lwkt_reltoken(&machine->token);
	return error;
}
