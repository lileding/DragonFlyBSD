/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * VMM core vCPU model.
 */
#include <sys/errno.h>
#include <sys/thread2.h>
#include "vmm_internal.h"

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
