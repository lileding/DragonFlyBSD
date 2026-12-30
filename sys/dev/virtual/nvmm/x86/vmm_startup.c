/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * x86 vCPU state shared by SVM and VMX.
 */
#include <sys/param.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/thread2.h>
#include <vm/vm.h>
#include <vm/vm_map.h>
#include <machine/cpufunc.h>
#include <machine/segments.h>

#include "../vmm_internal.h"
#include "nvmm_x86_internal.h"
#include "vmm_startup.h"
#include "vmm_interrupt.h"

void
vmm_vcpu_event_result(struct nvmm_cpu *vcpu, bool reinjected)
{
	const struct vmm_interrupt_ops *ops = vcpu->machine->irqchip;

	if (ops != NULL)
		ops->vcpu_event_result(vcpu, reinjected);
}

void
vmm_vcpu_send_init(struct nvmm_cpu *target)
{
	/* Discard a stale SIPI here, not when the target consumes INIT. */
	atomic_store_rel_int(&target->sipi_pending, 0);
	atomic_store_rel_int(&target->init_pending, 1);
	vmm_vcpu_interrupt(target);
}

void
vmm_vcpu_send_sipi(struct nvmm_cpu *target, uint8_t vector)
{
	atomic_store_rel_int(&target->sipi_vector, vector);
	atomic_store_rel_int(&target->sipi_pending, 1);
	vmm_vcpu_interrupt(target);
}

static void
vmm_vcpu_handle_init(struct nvmm_cpu *vcpu)
{
	struct nvmm_vcpu_state *state = &vcpu->comm->state;
	uint32_t mxcsr_mask;
	uint64_t tsc;

	vmm_vcpu_pull_state(vcpu, NVMM_X64_STATE_FPU | NVMM_X64_STATE_MSRS);
	tsc = state->msrs[NVMM_X64_MSR_TSC];
	mxcsr_mask = state->fpu.fx_mxcsr_mask;
	if (mxcsr_mask == 0)
		mxcsr_mask = x86_fpu_mxcsr_mask;

	/* INIT leaves the backend TSC offset intact.  VM entry needs a busy TR. */
	*state = nvmm_x86_reset_state;
	state->msrs[NVMM_X64_MSR_TSC] = tsc;
	state->segs[NVMM_X64_SEG_TR].attrib.type = SDT_SYSBSY;
	state->fpu.fx_mxcsr_mask = mxcsr_mask;
	state->fpu.fx_mxcsr &= mxcsr_mask;
	vcpu->machine->irqchip->vcpu_reset(vcpu);
	vcpu->wait_sipi = true;
	vmm_vcpu_push_state(vcpu, NVMM_X64_STATE_ALL);
}

static void
vmm_vcpu_handle_sipi(struct nvmm_cpu *vcpu, uint8_t vector)
{
	struct nvmm_vcpu_state *state = &vcpu->comm->state;

	vmm_vcpu_pull_state(vcpu, NVMM_X64_STATE_SEGS | NVMM_X64_STATE_GPRS);
	state->segs[NVMM_X64_SEG_CS].selector = (uint16_t)vector << 8;
	state->segs[NVMM_X64_SEG_CS].base = (uint64_t)vector << 12;
	state->gprs[NVMM_X64_GPR_RIP] = 0;
	vmm_vcpu_push_state(vcpu, NVMM_X64_STATE_SEGS | NVMM_X64_STATE_GPRS);
	vcpu->wait_sipi = false;
}

/* The caller handles the interlocked sleep. */
int
vmm_vcpu_prepare(struct nvmm_cpu *vcpu)
{
	while (vcpu->cpuid != 0) {
		if (atomic_swap_int(&vcpu->init_pending, 0) != 0)
			vmm_vcpu_handle_init(vcpu);
		if (!vcpu->wait_sipi)
			break;
		if (atomic_swap_int(&vcpu->sipi_pending, 0) != 0) {
			vmm_vcpu_handle_sipi(vcpu,
			    atomic_load_acq_int(&vcpu->sipi_vector));
			return EINPROGRESS;
		}
		tsleep_interlock(vcpu, 0);
		if (atomic_load_acq_int(&vcpu->init_pending) == 0 &&
		    atomic_load_acq_int(&vcpu->sipi_pending) == 0)
			return EAGAIN;
		crit_enter();
		tsleep_remove(curthread);
		crit_exit();
	}
	if (vcpu->machine->irqchip->vcpu_prepare != NULL)
		vcpu->machine->irqchip->vcpu_prepare(vcpu);
	return 0;
}
