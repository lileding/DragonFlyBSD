/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * VMM core vCPU model.
 */
#include <sys/errno.h>
#include <sys/thread2.h>
#include <vm/vm.h>
#include <vm/vm_map.h>
#include "vmm_internal.h"
#include "vmm_io.h"
#include "x86/vmm_emul.h"
#include "x86/vmm_interrupt.h"
#include "x86/vmm_startup.h"
#include "x86/vmm_pic.h"

void
vmm_vcpu_init(struct nvmm_machine *machine, struct nvmm_cpu *vc)
{
	/* Reset only VMM state.  vmm_vcpu_enter() clears the exit on each run. */
	vc->machine = machine;
	vc->running_cpu = VMM_VCPU_OUTSIDE;
	vc->wake_pending = 0;
	vc->kick_pending = 0;
	vc->running = false;
	vc->destroying = false;
	vc->init_pending = 0;
	vc->sipi_pending = 0;
	vc->sipi_vector = 0;
	vc->wait_sipi = machine->irqchip != NULL && vc->cpuid != 0;
	vc->halted = false;
	vc->lapic = NULL;
}

int
vmm_vcpu_create(vmm_machine_t m, nvmm_cpuid_t id, vmm_vcpu_t *result)
{
	struct nvmm_cpu *vc;
	int error;

	if (m == NULL || result == NULL || id >= NVMM_MAX_VCPUS)
		return EINVAL;
	*result = NULL;
	vc = &m->cpus[id];
	if (vc->present)
		return EEXIST;
	vmm_vcpu_init(m, vc);
	vc->hcpu_last = -1;
	vc->comm = os_pagemem_zalloc(NVMM_COMM_PAGE_SIZE);
	if (vc->comm == NULL)
		return ENOMEM;
	error = nvmm_impl->vcpu_create(m, vc);
	if (error) {
		os_pagemem_free(vc->comm, NVMM_COMM_PAGE_SIZE);
		vc->comm = NULL;
		vc->cpudata = NULL;
		return error;
	}
	vc->present = true;
	os_atomic_inc_uint(&m->ncpus);
	vc->comm->state_wanted = NVMM_X64_STATE_ALL;
	nvmm_impl->vcpu_getstate(vc);
	*result = vc;
	return 0;
}

int
vmm_vcpu_destroy(vmm_vcpu_t vc)
{
	struct nvmm_machine *m;

	if (vc == NULL)
		return EINVAL;
	m = vc->machine;
	lwkt_gettoken(&m->token);
	if (vc->running || vc->destroying) {
		lwkt_reltoken(&m->token);
		return EBUSY;
	}
	vc->destroying = true;
	lwkt_reltoken(&m->token);
	nvmm_impl->vcpu_destroy(m, vc);
	os_pagemem_free(vc->comm, NVMM_COMM_PAGE_SIZE);
	vc->comm = NULL;
	vc->cpudata = NULL;
	vc->present = false;
	os_atomic_dec_uint(&m->ncpus);
	return 0;
}

struct nvmm_vcpu_state *
vmm_vcpu_state(vmm_vcpu_t vc)
{
	return &vc->comm->state;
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
static void
vmm_vcpu_signal(struct nvmm_cpu *vcpu, volatile int *pending)
{
	int cpu;

	atomic_swap_int(pending, 1);
	cpu = atomic_load_acq_int(&vcpu->running_cpu);
	if (cpu >= 0 && cpu != os_curcpu_number())
		lwkt_send_ipiq_bycpu(cpu, vmm_vcpu_kick_ipiq, NULL);
	wakeup(vcpu);
}

void
vmm_vcpu_interrupt(struct nvmm_cpu *vcpu)
{
	vmm_vcpu_signal(vcpu, &vcpu->wake_pending);
}

int
vmm_vcpu_kick(vmm_vcpu_t vc)
{
	if (vc == NULL)
		return EINVAL;
	if (vc->destroying)
		return EALREADY;
	vmm_vcpu_signal(vc, &vc->kick_pending);
	return 0;
}

int
vmm_vcpu_inject(vmm_vcpu_t vc, const struct nvmm_vcpu_event *event)
{
	if (vc == NULL || event == NULL)
		return EINVAL;
	if (event->type == NVMM_VCPU_EVENT_EXCP) {
		if (event->vector >= 32 ||
		    (event->vector >= 2 && event->vector <= 4))
			return EINVAL;
	} else if (event->type != NVMM_VCPU_EVENT_INTR) {
		return EINVAL;
	}
	lwkt_gettoken(&vc->machine->token);
	if (vc->running || vc->destroying || vc->comm->event_commit) {
		lwkt_reltoken(&vc->machine->token);
		return EBUSY;
	}
	vc->comm->event = *event;
	vc->comm->event_commit = true;
	vmm_vcpu_interrupt(vc);
	lwkt_reltoken(&vc->machine->token);
	return 0;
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
 * Only ioctl callers periodically yield to a waiting machine writer.
 * A host kick or signal interrupts the wait without retiring guest work.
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
		/* Pair with MSI publication before sampling running_cpu. */
		atomic_swap_int(&vcpu->running_cpu, VMM_VCPU_SLEEPING);
		if (!atomic_load_acq_int(&vcpu->wake_pending) &&
		    !atomic_load_acq_int(&vcpu->kick_pending)) {
			int error = tsleep(vcpu, PINTERLOCKED | PCATCH,
			    "nvmmhlt", vcpu->machine->owner ? hz / 10 : 0);

			atomic_store_rel_int(&vcpu->running_cpu, VMM_VCPU_OUTSIDE);

			if (error)
				return error;
			continue;
		}
		atomic_store_rel_int(&vcpu->running_cpu, VMM_VCPU_OUTSIDE);
		crit_enter();
		tsleep_remove(curthread);
		crit_exit();
		if (atomic_load_acq_int(&vcpu->kick_pending))
			return 0;
	}
}

static int
vmm_vcpu_enter(struct nvmm_cpu *vcpu, struct nvmm_vcpu_exit *exit)
{
	int error;

	bzero(exit, sizeof(*exit));
	for (;;) {
		error = vmm_vcpu_prepare(vcpu);
		if (error == EAGAIN) {
			/* prepare interlocked the sleep before this check. */
			if (atomic_load_acq_int(&vcpu->kick_pending)) {
				crit_enter();
				tsleep_remove(curthread);
				crit_exit();
				return 0;
			}
			error = tsleep(vcpu, PINTERLOCKED | PCATCH,
			    "vmmsipi", vcpu->machine->owner ? hz / 10 : 0);
			if (error)
				return error;
			continue;
		}
		if (error == EINPROGRESS)
			continue;
		if (error)
			return error;
		error = nvmm_impl->vcpu_run(vcpu->machine, vcpu, exit);
		if (error != EINPROGRESS)
			return error;
		/* A deferred IRQ exit completed after restoring host state. */
		if (atomic_load_acq_int(&vcpu->kick_pending) || os_return_needed())
			return 0;
	}
}

/* Keep HLT state across host returns for both frontends. */
int
vmm_vcpu_run_irqchip(struct nvmm_cpu *vcpu, struct nvmm_vcpu_exit *exit)
{
	int error;

	if (vcpu->halted) {
		bzero(exit, sizeof(*exit));
		error = vmm_vcpu_wait_halted(vcpu);
		if (error || vcpu->halted)
			return error;
	}
	error = vmm_vcpu_enter(vcpu, exit);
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

int
vmm_vcpu_run(vmm_vcpu_t vc, struct nvmm_vcpu_exit **reason)
{
	struct nvmm_machine *m;
	struct nvmm_vcpu_exit *exit;
	int error;

	if (vc == NULL || reason == NULL || curthread->td_lwp == NULL)
		return EINVAL;
	*reason = NULL;
	m = vc->machine;
	lwkt_gettoken(&m->token);
	if (vc->running || vc->destroying) {
		lwkt_reltoken(&m->token);
		return EBUSY;
	}
	vc->running = true;
	lwkt_reltoken(&m->token);

	exit = &vc->exit;
	for (;;) {
		error = vmm_vcpu_run_irqchip(vc, exit);
		if (error)
			break;
		if (vc->halted) {
			if (atomic_load_acq_int(&vc->kick_pending) || os_return_needed())
				break;
			continue;
		}
		if (vmm_irqchip_handles(exit)) {
			error = vmm_vcpu_irqchip_io(vc, exit);
			if (error)
				break;
		} else if (exit->reason == NVMM_VCPU_EXIT_IO) {
			vmm_vcpu_pull_state(vc, NVMM_X64_STATE_GPRS);
			error = vmm_io_handle_pio(m, vc, exit);
			if (!error)
				vmm_vcpu_push_state(vc, NVMM_X64_STATE_GPRS);
		} else if (exit->reason == NVMM_VCPU_EXIT_MEMORY) {
			if (exit->u.mem.gpa >= m->gpa_end)
				break;
			if (os_vmspace_fault(m->vm, exit->u.mem.gpa,
			    exit->u.mem.prot) != 0) {
				if (exit->u.mem.prot & VM_PROT_EXECUTE)
					break;
				error = vmm_vcpu_emulate(vc, exit);
				if (!error)
					vmm_vcpu_push_state(vc, NVMM_X64_STATE_GPRS);
			}
		} else {
			break;
		}
		if (error) {
			if (error == ENOENT || error == EOPNOTSUPP)
				error = 0;
			break;
		}
		exit->reason = NVMM_VCPU_EXIT_NONE;
		if (atomic_load_acq_int(&vc->kick_pending) || os_return_needed())
			break;
	}

	/* A kick racing a visible exit must not swallow it. */
	lwkt_gettoken(&m->token);
	if ((error == 0 || error == ERESTART) &&
	    atomic_swap_int(&vc->kick_pending, 0) &&
	    exit->reason == NVMM_VCPU_EXIT_NONE)
		error = EINTR;
	if (!error)
		*reason = exit;
	vc->running = false;
	lwkt_reltoken(&m->token);
	return error;
}
