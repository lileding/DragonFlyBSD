/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2011 NetApp, Inc.
 * All rights reserved.
 * Copyright (c) 2018, 2019 Joyent, Inc.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY NETAPP, INC ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL NETAPP, INC OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/* Private LAPIC state shared by the software and hardware backends. */
#ifndef VMM_LAPIC_H
#define VMM_LAPIC_H

#include <sys/taskqueue.h>
#include <machine_base/apic/apicreg.h>
#include "vmm_interrupt.h"
#include "vmm_ioapic.h"

#define VMM_LAPIC_FREQUENCY	10000000U
#define VMM_MAX_APIC_ID	0xfeU
#define NVMM_X64_MSR_APICBASE			0x01bU
#define VMM_APICBASE_BSP			0x00000100ULL
#define VMM_APICBASE_ENABLED		0x00000800ULL
#define VMM_APICBASE_ADDRESS		0xfffff000ULL

#define VMM_APIC_ID			0x020U
#define VMM_APIC_VERSION		0x030U
#define VMM_APIC_TPR			0x080U
#define VMM_APIC_APR			0x090U
#define VMM_APIC_PPR			0x0a0U
#define VMM_APIC_EOI			0x0b0U
#define VMM_APIC_RRR			0x0c0U
#define VMM_APIC_LDR			0x0d0U
#define VMM_APIC_DFR			0x0e0U
#define VMM_APIC_SVR			0x0f0U
#define VMM_APIC_TMR_BASE		0x180U
#define VMM_APIC_IRR_BASE		0x200U
#define VMM_APIC_ESR			0x280U
#define VMM_APIC_ICR_LOW		0x300U
#define VMM_APIC_ICR_HIGH		0x310U
#define VMM_APIC_LVTT			0x320U
#define VMM_APIC_LVT_THERMAL		0x330U
#define VMM_APIC_LVT_PERF			0x340U
#define VMM_APIC_LVT0			0x350U
#define VMM_APIC_LVT1			0x360U
#define VMM_APIC_LVT_ERROR		0x370U
#define VMM_APIC_TMICT			0x380U
#define VMM_APIC_TMCCT			0x390U
#define VMM_APIC_TDCR			0x3e0U
#define VMM_APIC_ISR_BASE			0x100U

#define VMM_APIC_SVR_VALID		0x000003ffU
#define VMM_APIC_DFR_FLAT		0xffffffffU
#define VMM_APIC_LVT_TIMER_MODE		0x00060000U
#define VMM_APIC_LVT_COMMON_VALID	\
	(APIC_LVT_VECTOR | APIC_LVT_DS | \
	 APIC_LVT_MASKED)
#define VMM_APIC_LVT_TIMER_VALID	\
	(VMM_APIC_LVT_COMMON_VALID | VMM_APIC_LVT_TIMER_MODE)
#define VMM_APIC_LVT_DELIVERY_VALID	\
	(VMM_APIC_LVT_COMMON_VALID | APIC_LVT_DM_MASK)
#define VMM_APIC_TIMER_DIVIDE_VALID	0x0000000bU

#define VMM_APICBASE_VALID	(VMM_APICBASE_BSP | \
	VMM_APICBASE_ENABLED | VMM_APICBASE_ADDRESS)

#define VMM_APIC_ICR_DEST_BROADCAST	0xffU

#define VMM_MSI_ADDRESS_BASE		0xfee00000ULL
#define VMM_MSI_ADDRESS_DEST_MASK		0x000ff000ULL
#define VMM_MSI_ADDRESS_DEST_LOGICAL	__BIT(2)
#define VMM_MSI_ADDRESS_REDIRECTION_HINT	__BIT(3)
#define VMM_MSI_ADDRESS_CONTROL_MASK	(VMM_MSI_ADDRESS_DEST_LOGICAL | \
	VMM_MSI_ADDRESS_REDIRECTION_HINT)
#define VMM_MSI_DATA_VECTOR_MASK		0x000000ffU
#define VMM_MSI_DATA_DELIVERY_MASK		0x00000700U
#define VMM_MSI_DATA_LEVEL_ASSERT		__BIT(14)
#define VMM_MSI_DATA_TRIGGER_LEVEL		__BIT(15)
#define VMM_MSI_DATA_ALLOWED		(VMM_MSI_DATA_VECTOR_MASK | \
	VMM_MSI_DATA_DELIVERY_MASK | VMM_MSI_DATA_LEVEL_ASSERT | \
	VMM_MSI_DATA_TRIGGER_LEVEL)

struct vmm_lapic_machine {
	struct lwkt_token token;
	/* MSI takes only this lock; control paths take the token first. */
	struct spinlock target_lock;
	const struct vmm_softirq_arch *arch;
	vm_page_t apic_access_page;
	/* Only AVIC uses the hardware tables and per-pin EOI snapshots. */
	/* Other VMRUNs can still hold an old physical-table entry. */
	struct {
		void *page;
		paddr_t pa;
	} backing[NVMM_MAX_VCPUS];
	uint64_t *physical_table;
	paddr_t physical_table_pa;
	uint32_t *logical_table;
	paddr_t logical_table_pa;
	uint64_t remote_targets[VMM_IOAPIC_PINS][(NVMM_MAX_VCPUS + 63) / 64];
	struct vmm_ioapic ioapic;
	struct vmm_lapic *targets[VMM_MAX_APIC_ID + 1];
};

struct vmm_lapic {
	struct vmm_lapic_machine *machine;
	struct nvmm_cpu *vcpu;
	struct task wake_task;
	void *apic_page;
	paddr_t apic_page_pa;
	uint32_t apic_id;
	uint64_t apic_base;
	int table_cpu;			/* Last AVIC physical table owner */
	volatile u_long pir[4];		/* APICv requests drained on entry */
	unsigned int eoi_dirty;		/* VMCS EOI bitmap words to refresh */
	volatile u_long level[4];	/* IOAPIC requests awaiting acceptance */
	bool svr_enabled;		/* Last software enable state */
	bool delivery_pending;
	volatile u_int nmi_pending;
	bool nmi_delivery_pending;
	/* VM entry cannot sleep while racing the timer callout. */
	struct spinlock timer_lock;
	struct callout timer_callout;
	uint32_t timer_lvtt;
	uint32_t timer_tmict;
	uint32_t timer_tdcr;
	uint32_t timer_divisor;
	uint64_t timer_interval_tsc;
	uint64_t timer_deadline_tsc;
	bool timer_active;
	bool timer_expired;
};

static inline uint32_t
vmm_lapic_load(const struct vmm_lapic *vcpu, uint32_t reg)
{
	volatile uint32_t *value;

	value = (volatile uint32_t *)((uint8_t *)vcpu->apic_page + reg);
	return *value;
}

static inline void
vmm_lapic_store(const struct vmm_lapic *vcpu, uint32_t reg,
    uint32_t value)
{
	volatile uint32_t *slot;

	slot = (volatile uint32_t *)((uint8_t *)vcpu->apic_page + reg);
	*slot = value;
}

static inline bool
vmm_lapic_match_dest(struct vmm_lapic *target, uint8_t dest,
    bool logical)
{
	uint32_t dfr, ldr;

	if (dest == VMM_APIC_ICR_DEST_BROADCAST)
		return true;
	if (!logical)
		return dest == target->apic_id;
	dfr = vmm_lapic_load(target, VMM_APIC_DFR);
	ldr = vmm_lapic_load(target, VMM_APIC_LDR) >> 24;
	switch (dfr & APIC_DFR_MODEL_MASK) {
	case APIC_DFR_MODEL_FLAT:
		return (dest & ldr) != 0;
	case APIC_DFR_MODEL_CLUSTER:
		return (dest >> 4) == (ldr >> 4) && (dest & ldr & 0xf) != 0;
	default:
		return false;
	}
}

static inline bool
vmm_lapic_match_icr(struct vmm_lapic *target,
    struct vmm_lapic *source, uint32_t low, uint32_t high)
{
	switch (low & APIC_DEST_MASK) {
	case APIC_DEST_SELF:
		return target == source;
	case APIC_DEST_ALLESELF:
		return target != source;
	case 0:
		return vmm_lapic_match_dest(target, high >> 24,
		    (low & APIC_DESTMODE_LOG) != 0);
	default:
		return true;	/* All including self. */
	}
}

bool vmm_lapic_prepare_entry(struct nvmm_cpu *);
void vmm_lapic_timer_sync(struct vmm_lapic *);
bool vmm_lapic_write_needs_token(struct vmm_lapic *, uint32_t);
int vmm_lapic_write(struct vmm_lapic *, uint32_t, uint32_t);
bool vmm_lapic_route_icr_locked(struct vmm_lapic *, uint32_t, uint32_t);
enum vmm_irq_exit vmm_lapic_try_exit(struct nvmm_cpu *, uint64_t, uint64_t,
    uint64_t);
int vmm_lapic_complete_exit(struct nvmm_cpu *, uint64_t, uint64_t, uint64_t,
    struct nvmm_vcpu_exit *);

bool vmm_svm_avic_available(void);
int vmm_svm_avic_init(struct vmm_lapic_machine *);
void vmm_svm_avic_fini(struct vmm_lapic_machine *);
void vmm_svm_avic_attach(struct vmm_lapic *);
void vmm_svm_avic_detach(struct vmm_lapic *);
void vmm_svm_avic_logical_update_locked(struct vmm_lapic *);
void vmm_svm_avic_doorbell(int);
void vmm_svm_avic_notify_posted(struct vmm_lapic *);
void vmm_svm_avic_vcpu_prepare(struct nvmm_cpu *);
void vmm_svm_avic_vcpu_enter(struct nvmm_cpu *);
void vmm_svm_avic_vcpu_leave(struct nvmm_cpu *);
bool vmm_svm_ioapic_scan_eoi_locked(struct vmm_lapic_machine *);
enum vmm_irq_exit vmm_svm_avic_vcpu_exit(struct nvmm_cpu *, uint64_t, uint64_t,
    uint64_t);
bool vmm_svm_avic_vcpu_exit_locked(struct nvmm_cpu *, uint64_t, uint64_t,
    uint64_t);

#endif /* VMM_LAPIC_H */
