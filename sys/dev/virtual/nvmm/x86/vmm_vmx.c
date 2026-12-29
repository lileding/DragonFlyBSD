/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * VMM Intel VMX kernel runtime.
 */
#include <sys/param.h>
#include <sys/errno.h>
#include <sys/kernel.h>
#include <sys/sysctl.h>
#include <sys/mman.h>
#include <sys/systm.h>

#include "../vmm_internal.h"
#include "vmm_vmx.h"
#include "vmm_interrupt.h"

SYSCTL_NODE(_hw, OID_AUTO, vmm, CTLFLAG_RW, 0, "VMM configuration");

static int vmm_vmx_apicv_supported;
static int vmm_vmx_apicv_enable;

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

const struct vmm_interrupt_ops *
vmm_vmx_default_irqchip(void)
{
	return atomic_load_acq_int(&vmm_vmx_apicv_enable) ?
	    &vmm_vmx_apicv_ops : &vmm_softirq_ops;
}

static int vmm_vmx_sysctl_apicv_enable(SYSCTL_HANDLER_ARGS);

SYSCTL_PROC(_hw_vmm, OID_AUTO, apicv_enable, CTLTYPE_INT | CTLFLAG_RW,
	NULL, 0, vmm_vmx_sysctl_apicv_enable, "I",
	"Use Intel APICv for newly created VMM machines");
SYSCTL_INT(_hw_vmm, OID_AUTO, apicv_available, CTLFLAG_RD,
	&vmm_vmx_apicv_supported, 0, "Intel APICv hardware is available");

static int
vmm_vmx_sysctl_apicv_enable(SYSCTL_HANDLER_ARGS)
{
	int enable;
	int error;

	enable = atomic_load_acq_int(&vmm_vmx_apicv_enable);
	error = sysctl_handle_int(oidp, &enable, 0, req);
	if (error != 0 || req->newptr == NULL)
		return error;
	if (enable != 0 && enable != 1)
		return EINVAL;
	if (os_atomic_load_uint(&nvmm_nmachines) != 0)
		return EBUSY;
	if (enable && !vmm_vmx_apicv_supported)
		return ENOTSUP;
	atomic_store_rel_int(&vmm_vmx_apicv_enable, enable);
	return 0;
}

void
vmm_vmx_init(bool supported)
{
	vmm_vmx_apicv_supported = supported;
	atomic_store_rel_int(&vmm_vmx_apicv_enable, supported);
}
