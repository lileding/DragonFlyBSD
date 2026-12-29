/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Intel VMX backend private entry points.
 */
#ifndef VMM_VMX_H
#define VMM_VMX_H

struct nvmm_cpu;
struct nvmm_vcpu_exit;

void vmm_vmx_init(bool);
const struct vmm_interrupt_ops *vmm_vmx_default_irqchip(void);
enum vmm_irq_exit vmm_vmx_exit_apicv(struct nvmm_cpu *, uint64_t exitcode,
    uint64_t qualification, struct nvmm_vcpu_exit *);

/* VMX exit codes consumed internally by interrupt implementations. */
#define VMM_VMX_EXIT_APIC_ACCESS	44U
#define VMM_VMX_EXIT_VEOI		45U
#define VMM_VMX_EXIT_APIC_WRITE		56U

/* The caller owns the current VMCS during vCPU entry. */
void nvmm_vmx_vcpu_set_eoi_exit(unsigned int, uint64_t);
void nvmm_vmx_vcpu_set_rvi(uint8_t vector);

#endif /* VMM_VMX_H */
