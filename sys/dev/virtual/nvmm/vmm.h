/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * DragonFly vmm public kernel API.
 */
#ifndef VMM_H
#define VMM_H

#include <sys/types.h>
#include <dev/virtual/nvmm/nvmm.h>

#ifndef _KERNEL
#include <stdbool.h>
#endif

struct vmspace;
struct nvmm_machine;
struct nvmm_cpu;

/* Opaque runtime handles created and destroyed only through this API. */
typedef struct nvmm_machine *vmm_machine_t;
typedef struct nvmm_cpu *vmm_vcpu_t;

/*
 * Create a machine with an in-kernel IRQchip, accelerated when available.
 * Supply a fresh, private guest vmspace with the APIC ranges unbacked.
 * VMM converts its pmap for nested paging.  The caller owns the vmspace;
 * release it with vmspace_rel() after failure or successful destruction.
 * Never reuse it as a host vmspace.  Returns EBUSY while draining.
 */
int vmm_machine_create(struct vmspace *vmspace, vmm_machine_t *machine);

/*
 * Post an MSI without sleeping.  May be called with a spin lock held.
 * The caller keeps the machine and its IRQchip alive throughout.
 * Success indicates a matching destination, not guest acceptance.
 */
int vmm_machine_send_msi(vmm_machine_t machine, uint64_t address,
	uint32_t data);

/*
 * Drive the matching IOAPIC pin (0..23), without PC IRQ overrides.
 * Lines 0..15 also drive the PIC except for its private cascade line 2.
 * Supply the aggregate line level; deassert it when the last source clears.
 * May sleep.  Do not call while holding a spin lock.
 */
int vmm_machine_set_irq_line(vmm_machine_t machine, uint32_t gsi, bool asserted);

/*
 * Serialize topology changes and quiesce users before destruction.
 * Reserve cpuid and initialize architectural reset state.  Returns EINVAL
 * for an invalid slot and EEXIST while a slot is reserved.  The caller
 * must stop all users of the handle before destroying or reusing the slot.
 */
int vmm_vcpu_create(vmm_machine_t machine, nvmm_cpuid_t cpuid,
    vmm_vcpu_t *vcpu);

/*
 * Borrow the shared state until destroy.  This does not synchronize data.
 * External callers must have exclusive access to a stopped vCPU.  Pull
 * before reading or partially modifying a group, then push changed groups.
 * Interrupt windows and pending event status remain backend-owned.
 */
struct nvmm_vcpu_state *vmm_vcpu_state(vmm_vcpu_t vcpu);

/* Fetch missing NVMM_X64_STATE_* groups without overwriting pending edits. */
void vmm_vcpu_pull_state(vmm_vcpu_t vcpu, uint64_t flags);

/* Queue groups for the next entry.  Only push stopped state. */
void vmm_vcpu_push_state(vmm_vcpu_t vcpu, uint64_t flags);

/*
 * Runs a vCPU until it exits to the caller.  The backend resolves known
 * architectural exits and registered I/O in kernel; VMM resolves nested page
 * faults through the machine vmspace.  HLT sleeps inside run until a
 * deliverable event arrives.  A kick returns control to the caller without
 * resuming a halted guest.  On success *reason lasts until next run or destroy.
 * Call from an LWP with host interrupts enabled. Retry ERESTART after
 * servicing host work. A kick returns EINTR unless an architectural exit
 * is already available.
 * Returns EBUSY when another caller is running it.
 */
int vmm_vcpu_run(vmm_vcpu_t vcpu, struct nvmm_vcpu_exit **reason);

/*
 * Queue one architectural event directly, bypassing the LAPIC.  The caller
 * must stop the vCPU first.  Returns EBUSY if running or already queued.
 * The event is committed on guest entry after loading architectural state.
 */
int vmm_vcpu_inject(vmm_vcpu_t vcpu, const struct nvmm_vcpu_event *event);

/*
 * Requests that a running vCPU return promptly without changing guest state.
 * Also interrupts HLT and SIPI waits.  Returns EALREADY while destruction is
 * in progress.
 */
int vmm_vcpu_kick(vmm_vcpu_t vcpu);

/*
 * Returns EBUSY during run, including HLT and SIPI waits. Quiesce all other users first.
 */
int vmm_vcpu_destroy(vmm_vcpu_t vcpu);

/*
 * Destroys a machine after every vCPU has been destroyed.  The caller
 * must quiesce all callbacks. Clears the pmap CPU
 * mask after the IRQchip and backend have been torn down.
 * Returns EBUSY while a vCPU exists or is running.
 */
int vmm_machine_destroy(vmm_machine_t machine);

#endif /* VMM_H */
