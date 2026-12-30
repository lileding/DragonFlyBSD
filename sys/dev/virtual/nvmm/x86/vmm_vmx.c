/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * VMM Intel VMX kernel runtime.
 */
#include <sys/param.h>
#include <sys/mman.h>

#include "../vmm_internal.h"
#include "vmm_vmx.h"
#include "vmm_interrupt.h"

enum vmm_irq_exit
vmm_vmx_exit_apicv(struct nvmm_cpu *vcpu, uint64_t exitcode,
    uint64_t qualification, struct nvmm_vcpu_exit *exit)
{
	struct nvmm_machine *mach = vcpu->machine;
	enum vmm_irq_exit result = VMM_IRQ_UNHANDLED;

	if (mach->irqchip == &vmm_vmx_apicv_ops)
		result = mach->irqchip->vcpu_exit(vcpu, exitcode, qualification, 0);
	if (result == VMM_IRQ_UNHANDLED) {
		exit->reason = NVMM_VCPU_EXIT_INVALID;
		exit->u.inv.hwcode = exitcode;
	} else if (exitcode == VMM_VMX_EXIT_APIC_ACCESS) {
		/* Unlike APIC_WRITE, the instruction has not run. */
		exit->reason = NVMM_VCPU_EXIT_MEMORY;
		exit->u.mem.gpa = VMM_LAPIC_BASE + (qualification & 0xfff);
		exit->u.mem.prot = (qualification & 0x1000) ?
		    PROT_WRITE : PROT_READ;
		exit->u.mem.inst_len = 0;
	} else {
		exit->reason = NVMM_VCPU_EXIT_NONE;
	}
	return result;
}
