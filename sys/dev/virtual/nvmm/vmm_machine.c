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
#include "vmm_notify.h"
#include "vmm_io.h"
#ifdef __x86_64__
#include "x86/vmm_interrupt.h"
#include "x86/vmm_pic.h"
#include "x86/vmm_vmx.h"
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
	const struct vmm_interrupt_ops *ops;
	int error;

	if (op == NVMM_MACH_CONF_IRQCHIP_RESET) {
		if (m->irqchip == NULL)
			return ENOTSUP;
		for (unsigned i = 0; i < NVMM_MAX_VCPUS; ++i) {
			struct nvmm_cpu *vcpu = &m->cpus[i];

			if (!vcpu->present)
				continue;
			m->irqchip->vcpu_reset(vcpu);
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
	if (m->ncpus != 0 || (m->owner != NULL && vmm_notify_conflicts(m)) ||
	    vm_map_check_protection(map, IOAPIC_GPA, IOAPIC_GPA + PAGE_SIZE,
	    VM_PROT_NONE, FALSE) ||
	    vm_map_check_protection(map, LAPIC_GPA, LAPIC_GPA + PAGE_SIZE,
	    VM_PROT_NONE, FALSE))
		return EBUSY;

	pic = vmm_pic_alloc();
	if (pic == NULL)
		return ENOMEM;
	ops = vmm_vmx_default_irqchip();
	error = ops->machine_create(m);
	if (error) {
		vmm_pic_free(pic);
		return error;
	}
	m->pic = pic;
	m->irqchip = ops;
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

	if (machine == NULL)
		return EINVAL;
	if (machine->irqchip == NULL)
		return ENOTSUP;
	return machine->irqchip->irq_raise_msi(machine, address, data);
}

static int
vmm_machine_route_irq(vmm_machine_t machine, uint32_t gsi, uint32_t pin,
    bool level)
{
	int error;

	if (machine == NULL || pin >= 24)
		return EINVAL;

	lwkt_gettoken(&machine->token);
	if (machine->irqchip == NULL) {
		lwkt_reltoken(&machine->token);
		return ENOTSUP;
	}
	error = machine->irqchip->irq_set(machine, pin, level);
	/* Master IRQ2 is driven only by the slave PIC. */
	if (error == 0 && gsi < 16 && gsi != 2) {
		int vector;

		/* ISA lines feed both IOAPIC and 8259 PIC, like a physical PC. */
		error = vmm_pic_set_irq_machine_locked(machine, gsi, level,
		    &vector);
		if (error == 0 && vector >= 0)
			error = machine->irqchip->irq_raise_legacy(machine,
			    (uint8_t)vector);
	}
	lwkt_reltoken(&machine->token);
	return error;
}

int
vmm_machine_set_irq_line(vmm_machine_t machine, uint32_t gsi, bool asserted)
{
	return vmm_machine_route_irq(machine, gsi, gsi, asserted);
}

int
vmm_machine_pc_irq(struct nvmm_machine *machine, uint32_t irq, uint32_t level)
{
	/* PC timer: input 0 on the PIC, pin 2 on the IOAPIC. */
	if (irq == 2 || irq >= 24 || level > 1)
		return EINVAL;
	return vmm_machine_route_irq(machine, irq, irq == 0 ? 2 : irq, level);
}

/* Include in-progress kernel creates in the module's existing count. */
static struct lwkt_token vmm_token = LWKT_TOKEN_INITIALIZER(vmm);
static bool vmm_draining;

int
vmm_drain(void)
{
	lwkt_gettoken(&vmm_token);
	if (os_atomic_load_uint(&nvmm_nmachines) != 0) {
		lwkt_reltoken(&vmm_token);
		return EBUSY;
	}
	vmm_draining = true;
	lwkt_reltoken(&vmm_token);
	return 0;
}

int
vmm_machine_create(struct vmspace *vm, vmm_machine_t *result)
{
	struct nvmm_machine *m;
	int error;

	if (result == NULL || vm == NULL)
		return EINVAL;
	*result = NULL;
	lwkt_gettoken(&vmm_token);
	if (vmm_draining || nvmm_impl == NULL) {
		lwkt_reltoken(&vmm_token);
		return EBUSY;
	}
	os_atomic_inc_uint(&nvmm_nmachines);
	lwkt_reltoken(&vmm_token);

	m = os_mem_zalloc(sizeof(*m));
	if (m == NULL) {
		os_atomic_dec_uint(&nvmm_nmachines);
		return ENOMEM;
	}
	TAILQ_INIT(&m->io_list);
	m->vm = vm;
	m->gpa_end = NVMM_MAX_RAM;
	lwkt_token_init(&m->token, "vmmmach");
	for (unsigned i = 0; i < NVMM_MAX_VCPUS; i++)
		m->cpus[i].cpuid = i;
	pmap_maybethreaded(&vm->vm_pmap);
	error = nvmm_impl->machine_create(m);
	if (!error) {
		error = vmm_machine_configure_irqchip(m, NVMM_MACH_CONF_IRQCHIP);
		if (error)
			nvmm_impl->machine_destroy(m);
	}
	if (error) {
		os_mem_free(m, sizeof(*m));
		os_atomic_dec_uint(&nvmm_nmachines);
		return error;
	}
	*result = m;
	return 0;
}

int
vmm_machine_destroy(vmm_machine_t m)
{
	if (m == NULL)
		return EINVAL;
	if (m->ncpus != 0)
		return EBUSY;
	while (!TAILQ_EMPTY(&m->io_list))
		vmm_machine_untrap(m, TAILQ_FIRST(&m->io_list));
	vmm_machine_destroy_irqchip(m);
	nvmm_impl->machine_destroy(m);
	/* No vCPU or IRQchip mapping can use this guest pmap now. */
	pmap_del_all_cpus(m->vm);
	os_mem_free(m, sizeof(*m));
	os_atomic_dec_uint(&nvmm_nmachines);
	return 0;
}
