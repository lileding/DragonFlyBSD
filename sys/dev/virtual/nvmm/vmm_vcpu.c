/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * VMM core vCPU model.
 */
#include <sys/errno.h>
#include <sys/thread2.h>
#include "vmm_internal.h"
#include "x86/vmm_emul.h"
#include "x86/vmm_interrupt.h"
#include "x86/vmm_startup.h"
#include "x86/vmm_pic.h"

void
vmm_vcpu_init(struct nvmm_machine *machine, struct nvmm_cpu *vc)
{
	/* Preserve the slot's identity and mutex across incarnations. */
	bzero(&vc->comm, sizeof(*vc) - offsetof(struct nvmm_cpu, comm));
	vc->machine = machine;
	vc->hcpu_last = -1;
	vc->running_cpu = -1;
	vc->wait_sipi = machine->irqchip != NULL && vc->cpuid != 0;
}

void
vmm_vcpu_pull_state(struct nvmm_cpu *vcpu, uint64_t flags)
{
	struct nvmm_comm_page *comm = vcpu->comm;

	flags &= ~comm->state_cached;
	if (flags != 0) {
		comm->state_wanted = flags;
		nvmm_impl->vcpu_getstate(vcpu);
	}
}

void
vmm_vcpu_push_state(struct nvmm_cpu *vcpu, uint64_t flags)
{
	struct nvmm_comm_page *comm = vcpu->comm;

	comm->state_cached |= flags;
	comm->state_commit |= flags;
}

static void
vmm_vcpu_kick_ipiq(void *arg __unused)
{
}

/*
 * Publish the request before sampling running_cpu.  An entering vCPU
 * publishes its CPU before checking for work, so at least one side sees
 * the other.  A sleeping vCPU checks wake_pending after tsleep_interlock.
 */
void
vmm_vcpu_interrupt(struct nvmm_cpu *vcpu)
{
	int cpu;

	atomic_swap_int(&vcpu->wake_pending, 1);
	cpu = atomic_load_acq_int(&vcpu->running_cpu);
	if (cpu >= 0 && cpu != os_curcpu_number())
		lwkt_send_ipiq_bycpu(cpu, vmm_vcpu_kick_ipiq, NULL);
	wakeup(vcpu);
}

static int
vmm_vcpu_emulate(struct nvmm_cpu *vcpu, struct nvmm_vcpu_exit *exit)
{
	struct nvmm_machine *machine = vcpu->machine;

	/* Only an unbacked GPA needs state transfer and instruction fetch. */
	vmm_vcpu_pull_state(vcpu, NVMM_X64_STATE_GPRS |
	    NVMM_X64_STATE_SEGS | NVMM_X64_STATE_CRS |
	    NVMM_X64_STATE_MSRS);
	if (exit->u.mem.inst_len == 0) {
		const struct nvmm_vcpu_state *state = &vcpu->comm->state;
		uint64_t base, rip;

		base = state->segs[NVMM_X64_SEG_CS].attrib.l ?
		    0 : state->segs[NVMM_X64_SEG_CS].base;
		rip = state->gprs[NVMM_X64_GPR_RIP];
		if (rip > UINT64_MAX - base)
			return EOPNOTSUPP;
		exit->u.mem.inst_len = vmm_fetch_instruction(machine,
		    state, base + rip, exit->u.mem.inst_bytes,
		    sizeof(exit->u.mem.inst_bytes));
	}
	return vmm_emul_memory(vcpu, exit);
}

/*
 * The ioctl holds the machine reader and the vCPU mutex.  A signal or a
 * waiting writer must be able to regain control without advancing past HLT.
 */
static int
vmm_vcpu_wait_halted(struct nvmm_cpu *vcpu)
{
	const struct vmm_interrupt_ops *ops = vcpu->machine->irqchip;

	for (;;) {
		atomic_swap_int(&vcpu->wake_pending, 0);
		if (vcpu->comm->event_commit || ops->vcpu_runnable(vcpu)) {
			vcpu->halted = false;
			return 0;
		}
		tsleep_interlock(vcpu, 0);
		if (atomic_load_acq_int(&vcpu->wake_pending) == 0) {
			int error = tsleep(vcpu, PINTERLOCKED | PCATCH,
			    "nvmmhlt", hz / 10);

			if (error)
				return error;
			continue;
		}
		crit_enter();
		tsleep_remove(curthread);
		crit_exit();
	}
}

int
vmm_vcpu_run_irqchip(struct nvmm_cpu *vcpu, struct nvmm_vcpu_exit *exit)
{
	int error;

	bzero(exit, sizeof(*exit));
	if (vcpu->halted) {
		error = vmm_vcpu_wait_halted(vcpu);
		if (error)
			return error;
	}
	for (;;) {
		error = vmm_vcpu_prepare(vcpu);
		if (error == EAGAIN) {
			error = tsleep(vcpu, PINTERLOCKED | PCATCH,
			    "vmmsipi", hz / 10);
			if (error)
				return error;
			continue;
		}
		if (error != EINPROGRESS)
			break;
	}
	if (error)
		return error;
	error = nvmm_impl->vcpu_run(vcpu->machine, vcpu, exit);
	if (error)
		return error;
	if (exit->reason == NVMM_VCPU_EXIT_HALTED) {
		vcpu->halted = true;
		exit->reason = NVMM_VCPU_EXIT_NONE;
	}
	return 0;
}

int
vmm_vcpu_irqchip_io(struct nvmm_cpu *vcpu, struct nvmm_vcpu_exit *exit)
{
	int error;

	if (exit->reason == NVMM_VCPU_EXIT_IO) {
		vmm_vcpu_pull_state(vcpu, NVMM_X64_STATE_GPRS);
		error = vmm_pic_io(vcpu->machine, &vcpu->comm->state,
		    &exit->u.io);
	} else {
		error = vmm_vcpu_emulate(vcpu, exit);
	}
	if (error == 0)
		vmm_vcpu_push_state(vcpu, NVMM_X64_STATE_GPRS);
	return error;
}
