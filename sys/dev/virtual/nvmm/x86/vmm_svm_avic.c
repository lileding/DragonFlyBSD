/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * AMD Advanced Virtual Interrupt Controller support.
 *
 * The shared LAPIC owns the register page and routing. AVIC binds that
 * page to the hardware tables and handles hardware-specific exits.
 */
#include <sys/errno.h>
#include <sys/callout.h>
#include <sys/systm.h>
#include <sys/spinlock2.h>
#include <vm/vm.h>
#include <machine/clock.h>
#include <machine/segments.h>

#include "../vmm_internal.h"
#include "nvmm_x86_internal.h"
#include "vmm_lapic.h"

#define VMM_SVM_AVIC_PHYS_VALID	__BIT(63)
#define VMM_SVM_AVIC_PHYS_RUNNING	__BIT(62)
#define VMM_SVM_AVIC_HOST_APIC_ID_MASK	0xfffU
#define VMM_SVM_AVIC_LOGICAL_VALID	__BIT(31)
#define VMM_SVM_AVIC_LOGICAL_APIC_ID	__BITS(7, 0)
#define VMM_SVM_AVIC_DOORBELL_MSR	0xc001011bU

static bool vmm_svm_avic_ipi_enabled;

#define VMM_SVM_EXIT_AVIC_INCOMPLETE_IPI	0x0401ULL
#define VMM_SVM_EXIT_AVIC_NOACCEL		0x0402ULL
#define VMM_SVM_EXIT_IRET			0x0074ULL
#define VMM_SVM_EXIT_HLT			0x0078ULL
#define VMM_SVM_AVIC_IPI_INVALID_INT_TYPE	0U
#define VMM_SVM_AVIC_IPI_TARGET_NOT_RUNNING	1U
#define VMM_SVM_AVIC_IPI_INVALID_TARGET	2U
#define VMM_SVM_AVIC_IPI_INVALID_BACKING_PAGE	3U
#define VMM_SVM_AVIC_IPI_INVALID_VECTOR	4U
#define VMM_SVM_AVIC_NOACCEL_WRITE		__BIT(0)
#define VMM_SVM_AVIC_NOACCEL_OFFSET		0xff0U

bool
vmm_svm_avic_available(void)
{
	cpuid_desc_t desc;
	uint32_t family;
	uint32_t cpu;

	x86_get_cpuid(0x8000000a, &desc);
	if ((desc.edx & CPUID_8_0A_EDX_AVIC) == 0)
		return false;
	for (cpu = 0; cpu < ncpus; ++cpu) {
		if ((CPUID_TO_APICID(cpu) & ~VMM_SVM_AVIC_HOST_APIC_ID_MASK) != 0)
			return false;
	}
	x86_get_cpuid(1, &desc);
	family = (desc.eax >> 8) & 0x0fU;
	if (family == 0x0fU)
		family += (desc.eax >> 20) & 0xffU;
	/*
	 * Family 17h/18h erratum 1235 can lose the sender's incomplete-IPI
	 * wakeup.  Keep AVIC posted interrupts, but clear IsRunning to force
	 * guest IPIs through incomplete-IPI exits on the affected families.
	 *
	 * Keep direct IPI virtualization on newer families.
	 */
	vmm_svm_avic_ipi_enabled = family != 0x17U && family != 0x18U;
	if (!vmm_svm_avic_ipi_enabled) {
		kprintf("vmm: AVIC direct IPI disabled for AMD family %#x "
		    "(erratum 1235)\n", family);
	}
	return true;
}

int
vmm_svm_avic_init(struct vmm_lapic_machine *machine)
{
	int error;

	error = os_contigpa_zalloc(&machine->physical_table_pa,
	    (vaddr_t *)&machine->physical_table, 1);
	if (error != 0)
		return error;
	error = os_contigpa_zalloc(&machine->logical_table_pa,
	    (vaddr_t *)&machine->logical_table, 1);
	if (error != 0) {
		os_contigpa_free(machine->physical_table_pa,
		    (vaddr_t)machine->physical_table, 1);
		machine->physical_table = NULL;
	}
	return error;
}

void
vmm_svm_avic_fini(struct vmm_lapic_machine *machine)
{
	for (unsigned int i = 0; i < NVMM_MAX_VCPUS; ++i) {
		if (machine->backing[i].page != NULL)
			os_contigpa_free(machine->backing[i].pa,
			    (vaddr_t)machine->backing[i].page, 1);
	}
	os_contigpa_free(machine->logical_table_pa,
	    (vaddr_t)machine->logical_table, 1);
	os_contigpa_free(machine->physical_table_pa,
	    (vaddr_t)machine->physical_table, 1);
}

/* Publish and withdraw hardware entries under the LAPIC machine token. */
void
vmm_svm_avic_attach(struct vmm_lapic *avic)
{
	struct vmm_lapic_machine *machine = avic->machine;

	avic->table_cpu = -1;
	machine->physical_table[avic->apic_id] = avic->apic_page_pa |
	    VMM_SVM_AVIC_PHYS_VALID;
	vmm_svm_avic_logical_update_locked(avic);
	cpu_mfence();
}

void
vmm_svm_avic_detach(struct vmm_lapic *avic)
{
	struct vmm_lapic_machine *machine = avic->machine;
	unsigned int id = avic->apic_id;

	machine->physical_table[id] = 0;
	vmm_svm_avic_logical_update_locked(avic);
	for (int pin = 0; pin < VMM_IOAPIC_PINS; ++pin)
		machine->remote_targets[pin][id / 64] &= ~(1ULL << (id % 64));
	cpu_mfence();
}

/* Caller holds machine->token. */
void
vmm_svm_avic_logical_update_locked(struct vmm_lapic *avic)
{
	struct vmm_lapic_machine *machine = avic->machine;
	uint32_t dfr;
	uint32_t ldr;
	uint32_t index;
	uint32_t logical_id;
	uint32_t i;

	for (i = 0; i < PAGE_SIZE / sizeof(uint32_t); ++i) {
		if ((machine->logical_table[i] &
		    (VMM_SVM_AVIC_LOGICAL_VALID | VMM_SVM_AVIC_LOGICAL_APIC_ID)) ==
		    (VMM_SVM_AVIC_LOGICAL_VALID | avic->apic_id))
			machine->logical_table[i] = 0;
	}
	if (machine->physical_table[avic->apic_id] == 0)
		return;
	dfr = vmm_lapic_load(avic, VMM_APIC_DFR);
	ldr = vmm_lapic_load(avic, VMM_APIC_LDR) >> 24;
	if ((dfr & APIC_DFR_MODEL_MASK) == APIC_DFR_MODEL_FLAT) {
		if (ldr == 0 || (ldr & (ldr - 1)) != 0)
			return;
		index = ffs(ldr) - 1;
	} else if ((dfr & APIC_DFR_MODEL_MASK) == APIC_DFR_MODEL_CLUSTER) {
		logical_id = ldr & 0x0fU;
		if (logical_id == 0 || (logical_id & (logical_id - 1)) != 0 ||
		    (ldr >> 4) >= 0x0fU)
			return;
		index = ((ldr >> 4) << 2) + ffs(logical_id) - 1;
	} else {
		return;
	}
	if (index < PAGE_SIZE / sizeof(uint32_t))
		machine->logical_table[index] = VMM_SVM_AVIC_LOGICAL_VALID |
		    avic->apic_id;
}

/* Retire each original recipient once, even if its vector is reused. */
static bool
vmm_svm_avic_eoi_pending(struct vmm_lapic_machine *machine, unsigned int pin)
{
	uint64_t *targets = machine->remote_targets[pin];
	uint8_t vector = machine->ioapic.rtbl[pin].remote_vector;
	unsigned int offset = (vector / 32) * 0x10;
	uint32_t bit = 1U << (vector % 32);
	bool pending = false;

	for (unsigned int i = 0; i < (NVMM_MAX_VCPUS + 63) / 64; ++i) {
		for (uint64_t mask = targets[i]; mask; mask &= mask - 1) {
			unsigned int id = i * 64 + __builtin_ctzll(mask);
			struct vmm_lapic *target = machine->targets[id];

			if (target == NULL) {
				targets[i] &= ~(1ULL << (id % 64));
				continue;
			}
			/*
			 * A level request accepted by AVIC remains associated with
			 * this pin while its TMR bit and IRR/ISR state are live.
			 */
			if ((vmm_lapic_load(target,
			    VMM_APIC_TMR_BASE + offset) & bit) &&
			    ((vmm_lapic_load(target,
			    VMM_APIC_IRR_BASE + offset) & bit) ||
			    (vmm_lapic_load(target,
			    VMM_APIC_ISR_BASE + offset) & bit))) {
				pending = true;
			} else {
				targets[i] &= ~(1ULL << (id % 64));
			}
		}
	}
	return pending;
}

/* Hardware may retire an interrupt without an EOI exit. Hold machine->token. */
bool
vmm_svm_ioapic_scan_eoi_locked(struct vmm_lapic_machine *machine)
{
	struct vmm_ioapic *ioapic = &machine->ioapic;
	bool redelivered = false;
	uint32_t pins;

	for (pins = ioapic->pending_eoi; pins; pins &= pins - 1) {
		unsigned int pin = __builtin_ctz(pins);

		if (!vmm_svm_avic_eoi_pending(machine, pin) &&
		    vmm_ioapic_eoi_pin(ioapic, pin))
			redelivered = true;
	}
	return redelivered;
}

void
vmm_svm_avic_vcpu_prepare(struct nvmm_cpu *ncpu)
{
	struct vmm_lapic_machine *machine = ncpu->lapic->machine;

	if (atomic_load_acq_int(&machine->ioapic.pending_eoi) == 0)
		return;
	/* The machine token is safe here, before VMRUN disables GIF. */
	lwkt_gettoken(&machine->token);
	vmm_svm_ioapic_scan_eoi_locked(machine);
	lwkt_reltoken(&machine->token);
}

static void
vmm_svm_avic_load(struct vmm_lapic *avic)
{
	int cpu = os_curcpu_number();
	uint32_t apic_id;
	uint64_t entry;

	/* With IPIV disabled the hardware entry only changes on migration. */
	if (!vmm_svm_avic_ipi_enabled && avic->table_cpu == cpu)
		return;
	apic_id = CPUID_TO_APICID(cpu);
	KKASSERT((apic_id & ~VMM_SVM_AVIC_HOST_APIC_ID_MASK) == 0);
	avic->table_cpu = cpu;
	entry = avic->apic_page_pa | VMM_SVM_AVIC_PHYS_VALID | apic_id;
	if (vmm_svm_avic_ipi_enabled)
		entry |= VMM_SVM_AVIC_PHYS_RUNNING;
	atomic_store_rel_64(&avic->machine->physical_table[avic->apic_id], entry);
	cpu_mfence();
}

void
vmm_svm_avic_vcpu_enter(struct nvmm_cpu *ncpu)
{
	vmm_lapic_timer_sync(ncpu->lapic);
	/* Even a PIC or NMI entry needs a current physical table entry. */
	vmm_lapic_prepare_entry(ncpu);
	vmm_svm_avic_load(ncpu->lapic);
}

void
vmm_svm_avic_vcpu_leave(struct nvmm_cpu *ncpu)
{
	struct vmm_lapic *avic = ncpu->lapic;
	uint64_t entry;

	if (avic == NULL || !vmm_svm_avic_ipi_enabled)
		return;
	entry = avic->apic_page_pa | VMM_SVM_AVIC_PHYS_VALID |
	    CPUID_TO_APICID(avic->table_cpu);
	atomic_store_rel_64(&avic->machine->physical_table[avic->apic_id], entry);
	cpu_mfence();
}

void
vmm_svm_avic_doorbell(int cpu)
{
	wrmsr(VMM_SVM_AVIC_DOORBELL_MSR, CPUID_TO_APICID(cpu));
}

void
vmm_svm_avic_notify_posted(struct vmm_lapic *avic)
{
	int cpu;

	/*
	 * SVM publishes running_cpu before entry and clears it before the
	 * HLT path rechecks IRR.  Migration after this snapshot is harmless:
	 * the next VMRUN processes the pending interrupt on the new CPU.
	 */
	cpu = atomic_load_acq_int(&avic->vcpu->running_cpu);
	if (cpu < 0) {
		atomic_store_rel_int(&avic->vcpu->wake_pending, 1);
		wakeup(avic->vcpu);
	} else if (cpu != os_curcpu_number()) {
		vmm_svm_avic_doorbell(cpu);
	}
}

enum vmm_irq_exit
vmm_svm_avic_vcpu_exit(struct nvmm_cpu *ncpu,
    uint64_t exitcode, uint64_t exitinfo1, uint64_t exitinfo2)
{
	struct vmm_lapic *avic = ncpu->lapic;
	uint32_t offset;

	if (avic == NULL)
		return VMM_IRQ_UNHANDLED;
	if (exitcode == VMM_SVM_EXIT_IRET && avic->nmi_delivery_pending) {
		avic->nmi_delivery_pending = false;
		return VMM_IRQ_HANDLED;
	}
	if (exitcode == VMM_SVM_EXIT_HLT) {
		if (atomic_load_acq_int(&avic->machine->ioapic.pending_eoi) == 0)
			return VMM_IRQ_UNHANDLED;
	} else if (exitcode == VMM_SVM_EXIT_AVIC_NOACCEL) {
		if (((exitinfo1 >> 32) & VMM_SVM_AVIC_NOACCEL_WRITE) == 0 ||
		    (avic->apic_base & VMM_APICBASE_ENABLED) == 0)
			return VMM_IRQ_UNHANDLED;
		offset = exitinfo1 & VMM_SVM_AVIC_NOACCEL_OFFSET;
		if (!vmm_lapic_write_needs_token(avic, offset))
			return vmm_lapic_write(avic, offset,
			    vmm_lapic_load(avic, offset)) == 0 ?
			    VMM_IRQ_HANDLED : VMM_IRQ_UNHANDLED;
	} else if (exitcode != VMM_SVM_EXIT_AVIC_INCOMPLETE_IPI) {
		return VMM_IRQ_UNHANDLED;
	}
	return vmm_lapic_try_exit(ncpu, exitcode, exitinfo1, exitinfo2);
}

bool
vmm_svm_avic_vcpu_exit_locked(struct nvmm_cpu *ncpu,
    uint64_t exitcode, uint64_t exitinfo1, uint64_t exitinfo2)
{
	struct vmm_lapic *avic = ncpu->lapic;
	struct vmm_lapic_machine *machine = avic->machine;
	struct vmm_lapic *target;
	uint32_t cause, delivery, offset, id;

	if (exitcode == VMM_SVM_EXIT_HLT)
		return vmm_svm_ioapic_scan_eoi_locked(machine);
	if (exitcode == VMM_SVM_EXIT_AVIC_NOACCEL) {
		offset = exitinfo1 & VMM_SVM_AVIC_NOACCEL_OFFSET;
		return vmm_lapic_write(avic, offset,
		    vmm_lapic_load(avic, offset)) == 0;
	}
	cause = (uint32_t)(exitinfo2 >> 32);
	switch (cause) {
	case VMM_SVM_AVIC_IPI_TARGET_NOT_RUNNING:
		delivery = (uint32_t)exitinfo1 &
		    APIC_DELMODE_MASK;
		/*
		 * AVIC can retain a fixed IPI in IRR, but INIT, SIPI and NMI
		 * require software state transitions even when the target is
		 * currently parked.  In particular, INIT/SIPI must update the
		 * target's reset and startup-vector state before it is woken.
		 */
		if (delivery == APIC_DELMODE_INIT ||
		    delivery == APIC_DELMODE_STARTUP ||
		    delivery == APIC_DELMODE_NMI) {
			return vmm_lapic_route_icr_locked(avic, (uint32_t)exitinfo1,
			    (uint32_t)(exitinfo1 >> 32));
		}
		/*
		 * AVIC has already set IRR for every valid target.  IsRunning
		 * was clear.  Do not route or re-deliver this IPI: notify the
		 * selected targets exactly as Linux KVM does for an already-posted
		 * interrupt.  Active targets receive an AVIC doorbell; a blocked
		 * target consumes the wakeup from vmm_vcpu_wait_halted().
		 */
		for (id = 0; id < NVMM_MAX_VCPUS; ++id) {
			target = machine->targets[id];
			if (target == NULL ||
			    !vmm_lapic_match_icr(target, avic,
			    (uint32_t)exitinfo1, exitinfo1 >> 32))
				continue;
			vmm_svm_avic_notify_posted(target);
		}
		return true;
	case VMM_SVM_AVIC_IPI_INVALID_INT_TYPE:
	case VMM_SVM_AVIC_IPI_INVALID_TARGET:
		return vmm_lapic_route_icr_locked(avic,
		    (uint32_t)exitinfo1, (uint32_t)(exitinfo1 >> 32));
	case VMM_SVM_AVIC_IPI_INVALID_VECTOR:
		return true;
	case VMM_SVM_AVIC_IPI_INVALID_BACKING_PAGE:
		kprintf("vmm: AVIC incomplete IPI invalid backing page\n");
		return false;
	default:
		kprintf("vmm: AVIC incomplete IPI unknown cause %#x\n", cause);
		return false;
	}
}
