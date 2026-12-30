/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Private x86 interrupt controller interface.
 */
#ifndef VMM_INTERRUPT_H
#define VMM_INTERRUPT_H

#include <sys/types.h>
#include <vm/vm.h>

#define VMM_LAPIC_BASE		0xfee00000ULL

/* The error LVT is the last implemented entry. */
#define VMM_APIC_MAX_LVT		5U
#define VMM_APIC_VERSION_VALUE	((VMM_APIC_MAX_LVT << 16) | 0x14U)

struct nvmm_machine;
struct nvmm_cpu;

struct vmm_softirq_arch {
	uint64_t nmi_window_exitcode;
	int (*inject_interrupt)(struct nvmm_cpu *, uint8_t);
	bool (*interrupt_allowed)(struct nvmm_cpu *);
	void (*request_interrupt_window)(struct nvmm_cpu *);
	void (*request_tpr_window)(struct nvmm_cpu *, uint8_t);
};

enum vmm_irq_exit {
	VMM_IRQ_UNHANDLED,
	VMM_IRQ_HANDLED,
	VMM_IRQ_DEFER
};

struct vmm_interrupt_ops {
	int (*machine_create)(struct nvmm_machine *);
	void (*machine_reset)(struct nvmm_machine *);
	void (*machine_destroy)(struct nvmm_machine *);
	int (*irq_raise_msi)(struct nvmm_machine *, uint64_t, uint32_t);
	int (*irq_set)(struct nvmm_machine *, uint32_t, bool);
	int (*irq_raise_legacy)(struct nvmm_machine *, uint8_t);

	int (*vcpu_create)(struct nvmm_cpu *);
	void (*vcpu_destroy)(struct nvmm_cpu *);
	void (*vcpu_reset)(struct nvmm_cpu *);
	/* Optional, non-blocking check after arming the HLT wait. */
	bool (*vcpu_runnable)(struct nvmm_cpu *);
	/* Prepare may take the LAPIC token; enter and leave may not sleep. */
	void (*vcpu_prepare)(struct nvmm_cpu *);
	void (*vcpu_enter)(struct nvmm_cpu *);
	void (*vcpu_leave)(struct nvmm_cpu *);
	void (*vcpu_event_result)(struct nvmm_cpu *, bool);

	int (*vcpu_mmio)(struct nvmm_cpu *, uint64_t, bool, uint32_t *);
	/* ENOENT leaves the MSR to the CPU backend. */
	int (*vcpu_msr)(struct nvmm_cpu *, bool, uint32_t, uint64_t *);
	/* Defer before any side effect if the routing token is busy. */
	enum vmm_irq_exit (*vcpu_exit)(struct nvmm_cpu *, uint64_t, uint64_t,
	    uint64_t);
	bool (*vcpu_exit_locked)(struct nvmm_cpu *, uint64_t, uint64_t, uint64_t);
};

extern const struct vmm_interrupt_ops vmm_softirq_ops;
extern const struct vmm_interrupt_ops vmm_vmx_apicv_ops;
extern const struct vmm_interrupt_ops vmm_svm_avic_ops;

void vmm_vmx_init(bool);
void vmm_svm_init(bool);

#endif /* VMM_INTERRUPT_H */
