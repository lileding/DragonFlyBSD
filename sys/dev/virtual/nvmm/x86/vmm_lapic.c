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

/*
 * Adapted from FreeBSD bhyve's sys/amd64/vmm/io/vlapic.c.
 * APICv PIR handling follows bhyve intel/vmx.c (608e0be18459).
 * AVIC posts straight to IRR; APICv drains PIR on the target vCPU.
 * DragonFly supplies the timer callouts, guest entry and wakeup paths.
 */
#include <sys/errno.h>
#include <sys/callout.h>
#include <sys/kernel.h>
#include <sys/systm.h>
#include <sys/spinlock2.h>

#include <vm/pmap.h>
#include <vm/vm.h>
#include <vm/vm_page.h>
#include <vm/vm_page2.h>

#include <machine/clock.h>
#include <machine/smp.h>
#include <machine/segments.h>
#include "../vmm_internal.h"
#include "vmm_lapic.h"
#include "vmm_pic.h"
#include "nvmm_x86_internal.h"
#include "vmm_vmx.h"
#include "vmm_startup.h"

static inline bool
vmm_lapic_is_avic(const struct vmm_lapic_machine *machine)
{
	return machine->physical_table != NULL;
}

static inline bool
vmm_lapic_is_apicv(const struct vmm_lapic_machine *machine)
{
	return machine->apic_access_page != NULL &&
	    machine->physical_table == NULL;
}

static bool
vmm_lapic_enabled(const struct vmm_lapic *vcpu)
{

	return (vcpu->apic_base & VMM_APICBASE_ENABLED) != 0 &&
	    (vmm_lapic_load(vcpu, VMM_APIC_SVR) &
	    APIC_SVR_ENABLE) != 0;
}

static bool
vmm_lapic_accepts_pic(const struct vmm_lapic *vcpu)
{
	uint32_t lvt0;

	if ((vcpu->apic_base & VMM_APICBASE_ENABLED) == 0)
		return true;
	lvt0 = vmm_lapic_load(vcpu, VMM_APIC_LVT0);
	return (lvt0 & APIC_LVT_MASKED) == 0 &&
	    (lvt0 & APIC_LVT_DM_MASK) ==
	    APIC_LVT_DM_EXTINT;
}

static bool
vmm_lapic_set_intr_ready(struct vmm_lapic *vcpu, uint8_t vector,
    bool level)
{
	volatile uint32_t *irr;
	uint32_t offset = (vector / 32) * 0x10;
	uint32_t bit = 1U << (vector % 32);

	if (vmm_lapic_is_apicv(vcpu->machine)) {
		volatile u_long *word = &vcpu->pir[vector / 64];
		u_long bit = 1UL << (vector % 64);
		u_long old;

		/*
		 * Unlike hardware posting, the target drains whole words.
		 * Notify on the first request or a higher priority class:
		 * a halted vCPU may have ignored the previous class.
		 */
		old = __atomic_fetch_or(word, bit, __ATOMIC_ACQ_REL);
		return (old >> ((vector % 64) & ~15U)) == 0;
	}
	if (level) {
		volatile uint32_t *tmr = (volatile uint32_t *)
		    ((uint8_t *)vcpu->apic_page + VMM_APIC_TMR_BASE + offset);

		/*
		 * Set TMR before sampling ISR so AVIC traps a subsequent EOI.
		 * If this vector is already in service, its EOI belongs to
		 * the old interrupt, not the level we are about to post.
		 */
		atomic_set_int(tmr, bit);
		if (vmm_lapic_load(vcpu, VMM_APIC_ISR_BASE + offset) & bit)
			__atomic_fetch_or(&vcpu->level[vector / 64],
			    1UL << (vector % 64), __ATOMIC_RELEASE);
	}
	irr = (volatile uint32_t *)((uint8_t *)vcpu->apic_page +
	    VMM_APIC_IRR_BASE + offset);
	atomic_set_int(irr, bit);
	return true;
}

static bool
vmm_lapic_deliver(struct vmm_lapic *vcpu, uint8_t vector,
    bool level)
{
	if (vector < 32 || !vmm_lapic_enabled(vcpu))
		return false;
	if (vmm_lapic_set_intr_ready(vcpu, vector, level)) {
		cpu_mfence();
		if (vmm_lapic_is_avic(vcpu->machine))
			vmm_svm_avic_notify_posted(vcpu);
		else
			vmm_vcpu_interrupt(vcpu->vcpu);
	}
	/* IOAPIC remote IRR tracks delivery, not notification. */
	return true;
}

/* The eight 32-bit interrupt words are spaced 16 bytes apart. */
static uint8_t
vmm_lapic_highest_vector(struct vmm_lapic *vcpu, uint32_t reg)
{
	uint32_t *words, value;
	int i;

	words = (uint32_t *)((uint8_t *)vcpu->apic_page + reg);
	for (i = 7; i >= 1; i--) {
		value = atomic_load_acq_int(&words[i * 4]);
		if (value != 0)
			return i * 32 + fls(value) - 1;
	}
	return 0;
}

static uint8_t
vmm_lapic_ppr(struct vmm_lapic *vcpu)
{
	uint8_t tpr, isrv;

	tpr = vmm_lapic_load(vcpu, VMM_APIC_TPR);
	isrv = vmm_lapic_highest_vector(vcpu, VMM_APIC_ISR_BASE);
	return (isrv >> 4) > (tpr >> 4) ? isrv & 0xf0 : tpr;
}

static uint8_t
vmm_lapic_pending_intr(struct vmm_lapic *vcpu)
{
	uint8_t vector;

	/* Include requests already transferred to IRR but not yet accepted. */
	vector = vmm_lapic_highest_vector(vcpu, VMM_APIC_IRR_BASE);
	for (int i = 3; i >= 0; --i) {
		u_long bits = __atomic_load_n(&vcpu->level[i], __ATOMIC_ACQUIRE) |
		    __atomic_load_n(&vcpu->pir[i], __ATOMIC_ACQUIRE);
		if (bits != 0) {
			vector = MAX(vector, i * 64 + flsl(bits) - 1);
			break;
		}
	}
	/* Only EOI can unblock an in-service class. Check TPR separately. */
	if (vector != 0 && (vector >> 4) <=
	    (vmm_lapic_highest_vector(vcpu, VMM_APIC_ISR_BASE) >> 4))
		return 0;
	return vector;
}

static void
vmm_lapic_intr_accepted(struct vmm_lapic *vcpu, uint8_t vector,
    bool level)
{
	uint32_t *irrptr, *isrptr;
	int idx;

	/* Clear IRR on acceptance, never on exit: a new request may follow. */
	idx = (vector / 32) * 4;
	irrptr = (uint32_t *)((uint8_t *)vcpu->apic_page + VMM_APIC_IRR_BASE);
	atomic_clear_int(&irrptr[idx], 1U << (vector % 32));
	if (level) {
		uint32_t *tmr = (uint32_t *)((uint8_t *)vcpu->apic_page +
		    VMM_APIC_TMR_BASE);

		__atomic_fetch_and(&vcpu->level[vector / 64],
		    ~(1UL << (vector % 64)), __ATOMIC_ACQ_REL);
		tmr[idx] |= 1U << (vector % 32);
	}
	isrptr = (uint32_t *)((uint8_t *)vcpu->apic_page + VMM_APIC_ISR_BASE);
	isrptr[idx] |= 1U << (vector % 32);
}

/* Retire the ISR bit before reasserting a level interrupt. */
static void
vmm_lapic_finish_eoi(struct vmm_lapic *vcpu, uint8_t vector)
{
	uint32_t reg = VMM_APIC_TMR_BASE + (vector / 32) * 16;
	uint32_t bit = 1U << (vector % 32);
	uint32_t tmr = vmm_lapic_load(vcpu, reg);

	if (vmm_lapic_is_apicv(vcpu->machine))
		vcpu->eoi_dirty |= 1U << (vector / 64);
	if ((tmr & bit) == 0)
		return;
	if (vmm_lapic_is_avic(vcpu->machine)) {
		u_long mask = 1UL << (vector % 64);

		/*
		 * An edge EOI may have completed in hardware without an exit.
		 * Keep TMR only if the overlapping request is still queued.
		 */
		if ((__atomic_fetch_and(&vcpu->level[vector / 64], ~mask,
		    __ATOMIC_ACQ_REL) & mask) &&
		    (vmm_lapic_load(vcpu, VMM_APIC_IRR_BASE +
		    (vector / 32) * 16) & bit))
			return;
	}
	vmm_lapic_store(vcpu, reg, tmr & ~bit);
	if (!vmm_lapic_is_avic(vcpu->machine)) {
		ASSERT_LWKT_TOKEN_HELD_EXCL(&vcpu->machine->token);
		vmm_ioapic_eoi(&vcpu->machine->ioapic, vector);
	}
}

static void
vmm_lapic_process_eoi(struct vmm_lapic *vcpu)
{
	uint32_t *isrptr;
	uint8_t vector;

	vector = vmm_lapic_highest_vector(vcpu, VMM_APIC_ISR_BASE);
	if (vector == 0)
		return;
	isrptr = (uint32_t *)((uint8_t *)vcpu->apic_page + VMM_APIC_ISR_BASE);
	atomic_clear_int(&isrptr[(vector / 32) * 4], 1U << (vector % 32));
	vmm_lapic_finish_eoi(vcpu, vector);
	if (vmm_lapic_is_avic(vcpu->machine))
		vmm_svm_ioapic_scan_eoi_locked(vcpu->machine);
}

static int
vmm_lapic_timer_divisor(uint32_t dcr)
{
	switch (dcr & 0xB) {
	case APIC_TDCR_1:
	default:
		return (1);
	case APIC_TDCR_2:
		return (2);
	case APIC_TDCR_4:
		return (4);
	case APIC_TDCR_8:
		return (8);
	case APIC_TDCR_16:
		return (16);
	case APIC_TDCR_32:
		return (32);
	case APIC_TDCR_64:
		return (64);
	case APIC_TDCR_128:
		return (128);
	}
}

static void vmm_lapic_timer_timeout(void *);

static void
vmm_lapic_timer_schedule_locked(struct vmm_lapic *vcpu,
    uint64_t now)
{
	uint64_t delay;
	uint64_t callout_ticks;

	if (!vcpu->timer_active || vcpu->timer_deadline_tsc <= now ||
	    tsc_frequency == 0) {
		callout_stop_async(&vcpu->timer_callout);
		return;
	}
	delay = vcpu->timer_deadline_tsc - now;
	callout_ticks = (delay * hz + tsc_frequency - 1) / tsc_frequency;
	if (callout_ticks > INT_MAX)
		callout_ticks = INT_MAX;
	callout_reset(&vcpu->timer_callout, (int)MAX(callout_ticks, 1),
	    vmm_lapic_timer_timeout, vcpu);
}

static bool
vmm_lapic_timer_expire_locked(struct vmm_lapic *vcpu,
    uint64_t now)
{
	uint64_t periods;

	if (!vcpu->timer_active || now < vcpu->timer_deadline_tsc)
		return false;
	vmm_lapic_store(vcpu, VMM_APIC_TMCCT, 0);
	vcpu->timer_expired = true;
	if ((vcpu->timer_lvtt & VMM_APIC_LVT_TIMER_MODE) !=
	    APIC_LVTT_PERIODIC || vcpu->timer_interval_tsc == 0 ||
	    vcpu->timer_tmict == 0) {
		vcpu->timer_active = false;
		return true;
	}
	periods = (now - vcpu->timer_deadline_tsc) / vcpu->timer_interval_tsc +
	    1;
	if (periods > (UINT64_MAX - vcpu->timer_deadline_tsc) /
	    vcpu->timer_interval_tsc) {
		vcpu->timer_active = false;
		vcpu->timer_deadline_tsc = 0;
		return true;
	}
	vcpu->timer_deadline_tsc += periods * vcpu->timer_interval_tsc;
	vmm_lapic_store(vcpu, VMM_APIC_TMCCT,
	    vcpu->timer_tmict);
	return true;
}

static void
vmm_lapic_timer_timeout(void *argument)
{
	struct vmm_lapic *vcpu;
	uint64_t now;
	bool expired;

	vcpu = argument;
	now = rdtsc();
	spin_lock(&vcpu->timer_lock);
	expired = vmm_lapic_timer_expire_locked(vcpu, now);
	if (vcpu->timer_active)
		vmm_lapic_timer_schedule_locked(vcpu, now);
	if (expired && vmm_lapic_is_avic(vcpu->machine)) {
		uint32_t lvtt = vcpu->timer_lvtt;

		vcpu->timer_expired = false;
		spin_unlock(&vcpu->timer_lock);
		if ((lvtt & APIC_LVT_MASKED) == 0)
			vmm_lapic_deliver(vcpu,
			    lvtt & APIC_LVT_VECTOR, false);
		return;
	}
	spin_unlock(&vcpu->timer_lock);
	if (expired)
		vmm_vcpu_interrupt(vcpu->vcpu);
}

static void
vmm_lapic_timer_arm_locked(struct vmm_lapic *vcpu,
    uint32_t count)
{
	uint64_t delta;
	uint64_t now;

	callout_stop_async(&vcpu->timer_callout);
	vcpu->timer_expired = false;
	vcpu->timer_tmict = count;
	vmm_lapic_store(vcpu, VMM_APIC_TMICT, count);
	if (!vcpu->svr_enabled || count == 0 ||
	    (vcpu->timer_lvtt & VMM_APIC_LVT_TIMER_MODE) ==
	    APIC_LVTT_TSCDLT || tsc_frequency == 0) {
		vmm_lapic_store(vcpu, VMM_APIC_TMCCT, 0);
		vcpu->timer_active = false;
		vcpu->timer_interval_tsc = 0;
		vcpu->timer_deadline_tsc = 0;
		return;
	}
	vmm_lapic_store(vcpu, VMM_APIC_TMCCT, count);
	delta = ((_uint128_t)count * vcpu->timer_divisor * tsc_frequency +
	    VMM_LAPIC_FREQUENCY - 1) / VMM_LAPIC_FREQUENCY;
	if (delta == 0)
		delta = 1;
	now = rdtsc();
	vcpu->timer_interval_tsc = delta;
	vcpu->timer_deadline_tsc = UINT64_MAX - now < delta ?
	    UINT64_MAX : now + delta;
	vcpu->timer_active = true;
	vmm_lapic_timer_schedule_locked(vcpu, now);
}

/* AVIC may update timer registers without a software write exit. */
void
vmm_lapic_timer_sync(struct vmm_lapic *vcpu)
{
	uint32_t count, lvtt, tdcr;

	spin_lock(&vcpu->timer_lock);
	tdcr = vmm_lapic_load(vcpu, VMM_APIC_TDCR) &
	    VMM_APIC_TIMER_DIVIDE_VALID;
	lvtt = vmm_lapic_load(vcpu, VMM_APIC_LVTT) &
	    VMM_APIC_LVT_TIMER_VALID;
	count = vmm_lapic_load(vcpu, VMM_APIC_TMICT);
	if (tdcr != vcpu->timer_tdcr || lvtt != vcpu->timer_lvtt ||
	    count != vcpu->timer_tmict) {
		vcpu->timer_tdcr = tdcr;
		vcpu->timer_divisor = vmm_lapic_timer_divisor(tdcr);
		vcpu->timer_lvtt = lvtt;
		if (vcpu->timer_active || count != vcpu->timer_tmict)
			vmm_lapic_timer_arm_locked(vcpu, count);
	}
	spin_unlock(&vcpu->timer_lock);
}

static void
vmm_lapic_timer_arm(struct vmm_lapic *vcpu,
    uint32_t count)
{
	spin_lock(&vcpu->timer_lock);
	vmm_lapic_timer_arm_locked(vcpu, count);
	spin_unlock(&vcpu->timer_lock);
}

static void
vmm_lapic_timer_check(struct vmm_lapic *vcpu)
{
	uint64_t now;
	uint8_t vector;
	bool deliver;

	now = rdtsc();
	spin_lock(&vcpu->timer_lock);
	if (vmm_lapic_timer_expire_locked(vcpu, now) &&
	    vcpu->timer_active)
		vmm_lapic_timer_schedule_locked(vcpu, now);
	deliver = vcpu->timer_expired;
	vcpu->timer_expired = false;
	vector = vcpu->timer_lvtt & APIC_LVT_VECTOR;
	if ((vcpu->timer_lvtt & APIC_LVT_MASKED) != 0 || vector < 32)
		deliver = false;
	spin_unlock(&vcpu->timer_lock);
	/* Already running locally.  Preserve the HLT wakeup without a kick. */
	if (deliver && vmm_lapic_enabled(vcpu)) {
		vmm_lapic_set_intr_ready(vcpu, vector, false);
		atomic_store_rel_int(&vcpu->vcpu->wake_pending, 1);
	}
}

static int
vmm_lapic_read(struct vmm_lapic *vcpu, uint32_t reg,
    uint32_t *value)
{
	uint64_t now;

	if (reg > PAGE_SIZE - sizeof(*value) || (reg & 3) != 0)
		return EINVAL;
	if (reg == VMM_APIC_PPR) {
		*value = vmm_lapic_ppr(vcpu);
		return 0;
	}
	if (reg != VMM_APIC_TMCCT) {
		*value = vmm_lapic_load(vcpu, reg);
		/* Software IRR is the union of edge and level requests. */
		if (reg >= VMM_APIC_IRR_BASE &&
		    reg < VMM_APIC_IRR_BASE + 0x80 && (reg & 15) == 0) {
			unsigned int i = (reg - VMM_APIC_IRR_BASE) / 16;

			*value |= __atomic_load_n(&vcpu->level[i / 2],
			    __ATOMIC_ACQUIRE) >> ((i % 2) * 32);
		}
		return 0;
	}
	now = rdtsc();
	spin_lock(&vcpu->timer_lock);
	if (vcpu->timer_active && vcpu->timer_interval_tsc != 0 &&
	    now < vcpu->timer_deadline_tsc) {
		*value = (uint32_t)muldivu64(vcpu->timer_tmict,
		    vcpu->timer_deadline_tsc - now,
		    vcpu->timer_interval_tsc);
	} else {
		*value = vmm_lapic_load(vcpu, reg);
	}
	spin_unlock(&vcpu->timer_lock);
	return 0;
}

static int
vmm_lapic_vcpu_msr(struct nvmm_cpu *ncpu, bool write,
    uint32_t msr, uint64_t *value)
{
	struct vmm_lapic *vcpu = ncpu->lapic;

	if (msr != NVMM_X64_MSR_APICBASE || value == NULL)
		return ENOENT;
	if (!write) {
		*value = vcpu->apic_base;
		return 0;
	}
	if ((*value & ~VMM_APICBASE_VALID) != 0 ||
	    (*value & VMM_APICBASE_ADDRESS) != VMM_LAPIC_BASE)
		return EINVAL;
	spin_lock(&vcpu->machine->target_lock);
	vcpu->apic_base = *value;
	spin_unlock(&vcpu->machine->target_lock);
	return 0;
}

static void
vmm_lapic_write_svr(struct vmm_lapic *vcpu, uint32_t value)
{
	bool enabled = (value & APIC_SVR_ENABLE) != 0;
	uint32_t reg;

	/* Hardware may have already written SVR on the virtual APIC page. */
	spin_lock(&vcpu->machine->target_lock);
	vmm_lapic_store(vcpu, VMM_APIC_SVR, value & VMM_APIC_SVR_VALID);
	spin_unlock(&vcpu->machine->target_lock);
	if (vcpu->svr_enabled == enabled)
		return;

	spin_lock(&vcpu->timer_lock);
	vcpu->svr_enabled = enabled;
	if (!enabled) {
		vcpu->timer_lvtt |= APIC_LVT_MASKED;
		vmm_lapic_store(vcpu, VMM_APIC_LVTT, vcpu->timer_lvtt);
		for (reg = VMM_APIC_LVT_THERMAL; reg <= VMM_APIC_LVT_ERROR;
		    reg += 0x10)
			vmm_lapic_store(vcpu, reg,
			    vmm_lapic_load(vcpu, reg) | APIC_LVT_MASKED);
	}
	/* Keep the initial count, but do not restart a stopped one-shot. */
	if (!enabled || (vcpu->timer_lvtt & VMM_APIC_LVT_TIMER_MODE) ==
	    APIC_LVTT_PERIODIC)
		vmm_lapic_timer_arm_locked(vcpu, vcpu->timer_tmict);
	spin_unlock(&vcpu->timer_lock);
}

bool
vmm_lapic_write_needs_token(struct vmm_lapic *vcpu, uint32_t reg)
{
	return reg == VMM_APIC_ICR_LOW || reg == VMM_APIC_EOI ||
	    (vmm_lapic_is_avic(vcpu->machine) &&
	    (reg == VMM_APIC_LDR || reg == VMM_APIC_DFR));
}

int
vmm_lapic_write(struct vmm_lapic *vcpu, uint32_t reg,
    uint32_t value)
{
	if (!vcpu->svr_enabled && reg >= VMM_APIC_LVTT &&
	    reg <= VMM_APIC_LVT_ERROR)
		value |= APIC_LVT_MASKED;

	switch (reg) {
	case VMM_APIC_ICR_LOW:
		vmm_lapic_store(vcpu, reg, value);
		return vmm_lapic_route_icr_locked(vcpu, value,
		    vmm_lapic_load(vcpu, VMM_APIC_ICR_HIGH)) ? 0 : ENOTSUP;
	case VMM_APIC_ICR_HIGH:
		break;
	case VMM_APIC_TPR:
		value &= 0xffU;
		break;
	case VMM_APIC_LDR:
		value &= ~APIC_LDR_RESERVED;
		break;
	case VMM_APIC_DFR:
		value |= APIC_DFR_RESERVED;
		break;
	case VMM_APIC_EOI:
		vmm_lapic_process_eoi(vcpu);
		return 0;
	case VMM_APIC_ESR:
		value = 0;
		break;
	case VMM_APIC_LVTT:
		value &= VMM_APIC_LVT_TIMER_VALID;
		spin_lock(&vcpu->timer_lock);
		vcpu->timer_lvtt = value;
		vmm_lapic_store(vcpu, reg, value);
		/* Reprogramming a stopped timer must not reload it. */
		if (vcpu->timer_active)
			vmm_lapic_timer_arm_locked(vcpu, vcpu->timer_tmict);
		spin_unlock(&vcpu->timer_lock);
		return 0;
	case VMM_APIC_TMICT:
		vmm_lapic_timer_arm(vcpu, value);
		return 0;
	case VMM_APIC_TDCR:
		value &= VMM_APIC_TIMER_DIVIDE_VALID;
		spin_lock(&vcpu->timer_lock);
		vcpu->timer_tdcr = value;
		vcpu->timer_divisor = vmm_lapic_timer_divisor(value);
		vmm_lapic_store(vcpu, reg, value);
		if (vcpu->timer_active)
			vmm_lapic_timer_arm_locked(vcpu, vcpu->timer_tmict);
		spin_unlock(&vcpu->timer_lock);
		return 0;
	case VMM_APIC_SVR:
		vmm_lapic_write_svr(vcpu, value);
		return 0;
	case VMM_APIC_LVT_ERROR:
		value &= VMM_APIC_LVT_COMMON_VALID;
		break;
	case VMM_APIC_LVT_THERMAL:
	case VMM_APIC_LVT_PERF:
		value &= VMM_APIC_LVT_DELIVERY_VALID;
		break;
	case VMM_APIC_LVT0:
	case VMM_APIC_LVT1:
		value &= VMM_APIC_LVT_COMMON_VALID |
		    APIC_LVT_DM_MASK | APIC_LVT_POLARITY_MASK |
		    APIC_LVT_TRIG_MASK;
		break;
	default:
		return ENOENT;
	}
	if (reg == VMM_APIC_LDR || reg == VMM_APIC_DFR) {
		spin_lock(&vcpu->machine->target_lock);
		vmm_lapic_store(vcpu, reg, value);
		spin_unlock(&vcpu->machine->target_lock);
		if (vmm_lapic_is_avic(vcpu->machine))
			vmm_svm_avic_logical_update_locked(vcpu);
	} else {
		vmm_lapic_store(vcpu, reg, value);
	}
	return 0;
}

static void
vmm_lapic_wakeup(void *arg, int pending __unused)
{
	struct vmm_lapic *target = arg;

	wakeup(target->vcpu);
}

/* No IPIQ payload: the pending interrupt is already in the LAPIC. */
static void
vmm_lapic_ipi(int cpu)
{
	register_t flags;

	flags = intr_disable();
	cpu_send_ipiq(cpu);
	intr_restore(flags);
}

static void
vmm_lapic_notify(struct vmm_lapic *target, bool nmi)
{
	struct nvmm_cpu *vcpu = target->vcpu;
	int cpu, error;

	/* Publish before sampling the entry / sleep handshake. */
	atomic_swap_int(&vcpu->wake_pending, 1);
	cpu = atomic_load_acq_int(&vcpu->running_cpu);
	if (cpu == VMM_VCPU_SLEEPING) {
		error = taskqueue_enqueue(taskqueue_swi_mp, &target->wake_task);
		KKASSERT(error == 0);
	} else if (cpu >= 0 && cpu != os_curcpu_number()) {
		if (!nmi && vmm_lapic_is_avic(target->machine))
			vmm_svm_avic_doorbell(cpu);
		else
			vmm_lapic_ipi(cpu);
	}
}

static int
vmm_lapic_irq_raise_msi(struct nvmm_machine *mach,
    uint64_t address, uint32_t data)
{
	struct vmm_lapic_machine *machine = mach->lapic;
	struct vmm_lapic *target;
	uint32_t destination;
	uint32_t id, last;
	uint32_t vector;
	bool logical;
	bool nmi;
	bool delivered;

	if ((address & ~(VMM_MSI_ADDRESS_DEST_MASK |
	    VMM_MSI_ADDRESS_CONTROL_MASK)) != VMM_MSI_ADDRESS_BASE ||
	    (address & VMM_MSI_ADDRESS_REDIRECTION_HINT) != 0 ||
	    (data & ~VMM_MSI_DATA_ALLOWED) != 0 ||
	    ((data & VMM_MSI_DATA_DELIVERY_MASK) != 0 &&
	    (data & VMM_MSI_DATA_DELIVERY_MASK) != APIC_DELMODE_NMI) ||
	    (data & VMM_MSI_DATA_TRIGGER_LEVEL) != 0)
		return EOPNOTSUPP;
	nmi = (data & VMM_MSI_DATA_DELIVERY_MASK) ==
	    APIC_DELMODE_NMI;
	vector = data & VMM_MSI_DATA_VECTOR_MASK;
	if (!nmi && vector < 32)
		return EINVAL;
	destination = (address & VMM_MSI_ADDRESS_DEST_MASK) >> 12;
	logical = (address & VMM_MSI_ADDRESS_DEST_LOGICAL) != 0;
	delivered = false;
	spin_lock(&machine->target_lock);
	id = 0;
	last = VMM_MAX_APIC_ID;
	if (!logical && destination != VMM_APIC_ICR_DEST_BROADCAST)
		id = last = destination;
	for (; id <= last; ++id) {
		target = machine->targets[id];
		if (target != NULL &&
		    vmm_lapic_match_dest(target, destination, logical)) {
			if (nmi) {
				atomic_set_int(&target->nmi_pending, 1);
				vmm_lapic_notify(target, true);
			} else if (vmm_lapic_enabled(target) &&
			    vmm_lapic_set_intr_ready(target, vector, false)) {
				vmm_lapic_notify(target, false);
			}
			delivered = true;
		}
	}
	spin_unlock(&machine->target_lock);
	return delivered ? 0 : ENOENT;
}

static int
vmm_lapic_irq_set(struct nvmm_machine *mach,
    uint32_t gsi, bool level)
{
	struct vmm_lapic_machine *machine = mach->lapic;
	int error;

	lwkt_gettoken(&machine->token);
	error = vmm_ioapic_set_irq(&machine->ioapic, gsi, level);
	lwkt_reltoken(&machine->token);
	return error;
}

static int
vmm_lapic_raise_legacy(struct nvmm_machine *mach,
    uint8_t vector)
{
	struct vmm_lapic_machine *machine = mach->lapic;
	struct vmm_lapic *target;

	(void)vector;
	lwkt_gettoken(&machine->token);
	target = machine->targets[0];
	if (target == NULL) {
		lwkt_reltoken(&machine->token);
		return ENOENT;
	}
	vmm_vcpu_interrupt(target->vcpu);
	lwkt_reltoken(&machine->token);
	return 0;
}

static bool
vmm_lapic_ioapic_deliver(struct vmm_ioapic *ioapic,
    unsigned int pin, uint64_t entry)
{
	struct vmm_lapic_machine *machine;
	struct vmm_lapic *target;
	uint32_t destination, id;
	uint8_t vector = entry & IOART_INTVEC;
	bool delivered = false;
	uint64_t *recipients = NULL;

	machine = __containerof(ioapic, struct vmm_lapic_machine, ioapic);
	if ((entry & IOART_TRGRLVL) && vmm_lapic_is_avic(machine)) {
		/* Logical IDs and redirection entries can change before EOI. */
		recipients = machine->remote_targets[pin];
		bzero(recipients, sizeof(machine->remote_targets[pin]));
	}
	destination = entry >> 56;
	for (id = 0; id < NVMM_MAX_VCPUS; ++id) {
		target = machine->targets[id];
		if (target == NULL || !vmm_lapic_match_dest(target,
		    destination, (entry & IOART_DESTMOD) != 0))
			continue;
		if ((entry & IOART_TRGRLVL) && recipients == NULL) {
			if (!vmm_lapic_enabled(target))
				continue;
			/* APICv retries a level after the current ISR retires. */
			__atomic_fetch_or(&target->level[vector / 64],
			    1UL << (vector % 64), __ATOMIC_RELEASE);
			cpu_mfence();
			vmm_vcpu_interrupt(target->vcpu);
		} else if (!vmm_lapic_deliver(target, vector,
		    (entry & IOART_TRGRLVL) != 0))
			continue;
		if (recipients != NULL)
			recipients[id / 64] |= 1ULL << (id % 64);
		delivered = true;
	}
	return delivered;
}

bool
vmm_lapic_route_icr_locked(struct vmm_lapic *source,
    uint32_t low, uint32_t high)
{
	struct vmm_lapic_machine *machine = source->machine;
	struct vmm_lapic *target;
	uint32_t delivery;
	uint32_t id;
	uint32_t vector;

	delivery = low & APIC_DELMODE_MASK;
	vector = low & 0xffU;
	if (delivery != APIC_DELMODE_FIXED &&
	    delivery != APIC_DELMODE_NMI &&
	    delivery != APIC_DELMODE_INIT &&
	    delivery != APIC_DELMODE_STARTUP)
		return false;
	/* As in bhyve, INIT deassert does not reset the target CPU. */
	if (delivery == APIC_DELMODE_INIT &&
	    (low & APIC_TRIGMOD_MASK) == APIC_TRIGMOD_LEVEL &&
	    (low & APIC_LEVEL_MASK) == APIC_LEVEL_DEASSERT)
		return true;
	if (delivery == APIC_DELMODE_FIXED && vector < 16)
		return true;
	ASSERT_LWKT_TOKEN_HELD_EXCL(&machine->token);
	for (id = 0; id <= VMM_MAX_APIC_ID; ++id) {
		target = machine->targets[id];
		if (target == NULL ||
		    !vmm_lapic_match_icr(target, source, low, high))
			continue;
		switch (delivery) {
		case APIC_DELMODE_FIXED:
			vmm_lapic_deliver(target, (uint8_t)vector, false);
			break;
		case APIC_DELMODE_NMI:
			atomic_set_int(&target->nmi_pending, 1);
			vmm_vcpu_interrupt(target->vcpu);
			break;
		case APIC_DELMODE_INIT:
			vmm_vcpu_send_init(target->vcpu);
			break;
		case APIC_DELMODE_STARTUP:
			vmm_vcpu_send_sipi(target->vcpu, vector);
			break;
		}
	}
	return true;
}

/* Data accesses left to software by APICv, as in bhyve. */
static bool
vmm_vmx_apicv_access(uint32_t reg, bool write)
{
	if ((reg & 15) != 0)
		return false;
	switch (reg) {
	case VMM_APIC_APR:
	case VMM_APIC_PPR:
	case VMM_APIC_RRR:
	case VMM_APIC_TMCCT:
		return true;
	case VMM_APIC_VERSION:
	case VMM_APIC_ISR_BASE ... VMM_APIC_IRR_BASE + 0x70:
		return write;
	default:
		return false;
	}
}

static int
vmm_lapic_vcpu_mmio(struct nvmm_cpu *ncpu,
    uint64_t address,
    bool write, uint32_t *value)
{
	struct vmm_lapic *vcpu = ncpu->lapic;
	struct vmm_lapic_machine *machine = vcpu->machine;
	uint32_t reg;
	int error;

	if (address >= VMM_LAPIC_BASE &&
	    address < VMM_LAPIC_BASE + PAGE_SIZE) {
		if ((vcpu->apic_base & VMM_APICBASE_ENABLED) == 0)
			return ENOENT;
		reg = address - VMM_LAPIC_BASE;
		if (vmm_lapic_is_apicv(machine)) {
			if (!vmm_vmx_apicv_access(reg, write))
				return ENOENT;
			/* All registers on this path are read-only. */
			if (write)
				return 0;
		}
		if ((reg & 3) != 0)
			return ENOENT;
		if (!write)
			return vmm_lapic_read(vcpu, reg, value);
		if (!vmm_lapic_write_needs_token(vcpu, reg))
			return vmm_lapic_write(vcpu, reg, *value);
		lwkt_gettoken(&machine->token);
		error = vmm_lapic_write(vcpu, reg, *value);
		lwkt_reltoken(&machine->token);
		return error;
	}

	if (address != DEFAULT_IO_APIC_BASE &&
	    address != DEFAULT_IO_APIC_BASE + IOAPIC_WINDOW)
		return ENOENT;
	lwkt_gettoken(&machine->token);
	error = vmm_ioapic_mmio(&machine->ioapic, address, write, value);
	lwkt_reltoken(&machine->token);
	return error;
}

static void
vmm_lapic_machine_reset(struct nvmm_machine *machine)
{
	struct vmm_lapic_machine *lapic = machine->lapic;

	vmm_ioapic_reset(&lapic->ioapic);
}

static int
vmm_lapic_machine_create(struct nvmm_machine *machine)
{
	struct vmm_lapic_machine *lapic;

	lapic = os_mem_zalloc(sizeof(*lapic));
	if (lapic == NULL)
		return ENOMEM;
	lwkt_token_init(&lapic->token, "vmmirq");
	spin_init(&lapic->target_lock, "vmmtarget");
	lapic->arch = nvmm_impl->softirq_arch;
	lapic->ioapic.deliver = vmm_lapic_ioapic_deliver;
	machine->lapic = lapic;
	vmm_lapic_machine_reset(machine);
	return 0;
}

static void
vmm_lapic_machine_destroy(struct nvmm_machine *mach)
{
	struct vmm_lapic_machine *machine = mach->lapic;

	if (machine != NULL) {
		spin_uninit(&machine->target_lock);
		os_mem_free(machine, sizeof(*machine));
	}
	mach->lapic = NULL;
}

static int
vmm_lapic_hw_machine_create(struct nvmm_machine *machine)
{
	vm_page_t page;
	int error;

	error = vmm_lapic_machine_create(machine);
	if (error != 0)
		return error;
	/* Reserve the LAPIC GPA for VMX APIC-access virtualization. */
	page = vm_page_alloc(NULL, (vm_pindex_t)ticks,
	    VM_ALLOC_NORMAL | VM_ALLOC_SYSTEM | VM_ALLOC_FORCE_ZERO);
	if (page == NULL) {
		vmm_lapic_machine_destroy(machine);
		return ENOMEM;
	}
	page->valid = VM_PAGE_BITS_ALL;
	vm_page_wire(page);
	vm_page_wakeup(page);
	pmap_enter(vmspace_pmap(machine->vm), VMM_LAPIC_BASE, page,
	    VM_PROT_READ | VM_PROT_WRITE, 0, NULL);
	machine->lapic->apic_access_page = page;
	return 0;
}

static void
vmm_lapic_hw_machine_destroy(struct nvmm_machine *machine)
{
	vm_page_t page = machine->lapic->apic_access_page;

	pmap_remove(vmspace_pmap(machine->vm), VMM_LAPIC_BASE,
	    VMM_LAPIC_BASE + PAGE_SIZE);
	vm_page_busy_wait(page, FALSE, "vmmvap");
	vm_page_unwire(page, 0);
	vm_page_free(page);
	if (machine->lapic->physical_table != NULL)
		vmm_svm_avic_fini(machine->lapic);
	vmm_lapic_machine_destroy(machine);
}

static int
vmm_svm_avic_machine_create(struct nvmm_machine *machine)
{
	int error;

	error = vmm_lapic_hw_machine_create(machine);
	if (error != 0)
		return error;
	error = vmm_svm_avic_init(machine->lapic);
	if (error != 0)
		vmm_lapic_hw_machine_destroy(machine);
	return error;
}

static void
vmm_lapic_reset(struct vmm_lapic *vcpu)
{

	spin_lock(&vcpu->timer_lock);
	vcpu->svr_enabled = false;
	vcpu->timer_lvtt = APIC_LVT_MASKED;
	vcpu->timer_tmict = 0;
	vcpu->timer_tdcr = 0;
	vcpu->timer_divisor = 2;
	vcpu->timer_interval_tsc = 0;
	vcpu->timer_deadline_tsc = 0;
	spin_unlock(&vcpu->timer_lock);

	for (int i = 0; i < 4; ++i) {
		atomic_readandclear_long(&vcpu->pir[i]);
		atomic_readandclear_long(&vcpu->level[i]);
	}
	vcpu->eoi_dirty = 0xf;
	bzero(vcpu->apic_page, PAGE_SIZE);
	vmm_lapic_store(vcpu, VMM_APIC_ID, vcpu->apic_id << 24);
	vmm_lapic_store(vcpu, VMM_APIC_VERSION,
	    VMM_APIC_VERSION_VALUE);
	vmm_lapic_store(vcpu, VMM_APIC_DFR, VMM_APIC_DFR_FLAT);
	vmm_lapic_store(vcpu, VMM_APIC_SVR, 0xff);
	vmm_lapic_store(vcpu, VMM_APIC_LVTT,
	    APIC_LVT_MASKED);
	vmm_lapic_store(vcpu, VMM_APIC_LVT_THERMAL,
	    APIC_LVT_MASKED);
	vmm_lapic_store(vcpu, VMM_APIC_LVT_PERF,
	    APIC_LVT_MASKED);
	vmm_lapic_store(vcpu, VMM_APIC_LVT0,
	    vcpu->apic_id == 0 ? APIC_LVT_DM_EXTINT :
	    APIC_LVT_MASKED);
	vmm_lapic_store(vcpu, VMM_APIC_LVT1,
	    APIC_LVT_MASKED);
	vmm_lapic_store(vcpu, VMM_APIC_LVT_ERROR,
	    APIC_LVT_MASKED);
}

static int
vmm_lapic_vcpu_create(struct nvmm_cpu *vcpu)
{
	struct vmm_lapic_machine *machine = vcpu->machine->lapic;
	struct vmm_lapic *lapic;

	if (vcpu->cpuid >= NVMM_MAX_VCPUS || vcpu->cpuid > VMM_MAX_APIC_ID)
		return E2BIG;
	lapic = os_mem_zalloc(sizeof(*lapic));
	if (lapic == NULL)
		return ENOMEM;
	spin_init(&lapic->timer_lock, "vmmltimer");
	callout_init_mp(&lapic->timer_callout);
	lapic->machine = machine;
	lapic->vcpu = vcpu;
	TASK_INIT(&lapic->wake_task, 0, vmm_lapic_wakeup, lapic);
	lapic->apic_id = vcpu->cpuid;
	lapic->apic_base = VMM_LAPIC_BASE |
	    VMM_APICBASE_ENABLED;
	if (lapic->apic_id == 0)
		lapic->apic_base |= VMM_APICBASE_BSP;
	/* The slot mutex excludes concurrent creation of this APIC ID. */
	if (machine->backing[vcpu->cpuid].page != NULL) {
		lapic->apic_page = machine->backing[vcpu->cpuid].page;
		lapic->apic_page_pa = machine->backing[vcpu->cpuid].pa;
	} else if (os_contigpa_zalloc(&lapic->apic_page_pa,
	    (vaddr_t *)&lapic->apic_page, 1) != 0) {
		callout_terminate(&lapic->timer_callout);
		os_mem_free(lapic, sizeof(*lapic));
		return ENOMEM;
	}
	vmm_lapic_reset(lapic);
	/* First reset allocates storage. Cancel while the timer is inactive. */
	callout_reset(&lapic->timer_callout, hz, vmm_lapic_timer_timeout, lapic);
	callout_drain(&lapic->timer_callout);
	lwkt_gettoken(&machine->token);
	KKASSERT(machine->targets[lapic->apic_id] == NULL);
	if (vmm_lapic_is_avic(machine)) {
		machine->backing[vcpu->cpuid].page = lapic->apic_page;
		machine->backing[vcpu->cpuid].pa = lapic->apic_page_pa;
		vmm_svm_avic_attach(lapic);
	}
	vcpu->lapic = lapic;
	spin_lock(&machine->target_lock);
	machine->targets[lapic->apic_id] = lapic;
	spin_unlock(&machine->target_lock);
	lwkt_reltoken(&machine->token);
	return 0;
}

/* A timer can post to IRR after dropping timer_lock. Drain before reset. */
static void
vmm_lapic_timer_drain(struct vmm_lapic *vcpu)
{
	spin_lock(&vcpu->timer_lock);
	vcpu->timer_active = false;
	vcpu->timer_expired = false;
	callout_stop_async(&vcpu->timer_callout);
	spin_unlock(&vcpu->timer_lock);
	callout_drain(&vcpu->timer_callout);
}

static void
vmm_lapic_vcpu_reset(struct nvmm_cpu *ncpu)
{
	struct vmm_lapic *vcpu = ncpu->lapic;

	vmm_lapic_timer_drain(vcpu);
	lwkt_gettoken(&vcpu->machine->token);
	spin_lock(&vcpu->machine->target_lock);
	vcpu->apic_base = VMM_LAPIC_BASE |
	    VMM_APICBASE_ENABLED;
	if (ncpu->cpuid == 0)
		vcpu->apic_base |= VMM_APICBASE_BSP;
	vcpu->delivery_pending = false;
	atomic_clear_int(&vcpu->nmi_pending, 1);
	vcpu->nmi_delivery_pending = false;
	vmm_lapic_reset(vcpu);
	spin_unlock(&vcpu->machine->target_lock);
	if (vmm_lapic_is_avic(vcpu->machine))
		vmm_svm_avic_logical_update_locked(vcpu);
	lwkt_reltoken(&vcpu->machine->token);
	/* Both INIT and a full IRQchip reset discard in-flight injection. */
	nvmm_impl->vcpu_reset_intr(ncpu);
}

static void
vmm_lapic_vcpu_destroy(struct nvmm_cpu *ncpu)
{
	struct vmm_lapic *vcpu = ncpu->lapic;

	if (vcpu == NULL)
		return;
	lwkt_gettoken(&vcpu->machine->token);
	spin_lock(&vcpu->machine->target_lock);
	vcpu->machine->targets[vcpu->apic_id] = NULL;
	spin_unlock(&vcpu->machine->target_lock);
	if (vmm_lapic_is_avic(vcpu->machine))
		vmm_svm_avic_detach(vcpu);
	lwkt_reltoken(&vcpu->machine->token);
	taskqueue_drain(taskqueue_swi_mp, &vcpu->wake_task);
	vmm_lapic_timer_drain(vcpu);
	callout_terminate(&vcpu->timer_callout);
	/* Only machine teardown excludes every AVIC sender. */
	if (!vmm_lapic_is_avic(vcpu->machine))
		os_contigpa_free(vcpu->apic_page_pa, (vaddr_t)vcpu->apic_page, 1);
	os_mem_free(vcpu, sizeof(*vcpu));
	ncpu->lapic = NULL;
}

static bool
vmm_lapic_vcpu_runnable(struct nvmm_cpu *ncpu)
{
	struct vmm_lapic *vcpu = ncpu->lapic;
	uint8_t vector;

	if (vmm_lapic_is_avic(vcpu->machine))
		cpu_mfence();
	if (atomic_load_acq_int(&ncpu->init_pending) ||
	    (ncpu->wait_sipi && atomic_load_acq_int(&ncpu->sipi_pending)) ||
	    atomic_load_acq_int(&vcpu->nmi_pending))
		return true;
	if (!vcpu->machine->arch->interrupt_allowed(ncpu))
		return false;
	if (vmm_lapic_accepts_pic(vcpu)) {
		struct nvmm_machine *machine = ncpu->machine;
		int error;

		lwkt_gettoken(&machine->token);
		error = vmm_pic_peek_locked(machine, &vector);
		lwkt_reltoken(&machine->token);
		if (error == 0)
			return true;
	}
	if (!vmm_lapic_enabled(vcpu))
		return false;
	vmm_lapic_timer_check(vcpu);
	vector = vmm_lapic_pending_intr(vcpu);
	return (vector >> 4) > (vmm_lapic_load(vcpu, VMM_APIC_TPR) >> 4);
}

bool
vmm_lapic_prepare_entry(struct nvmm_cpu *ncpu)
{
	struct vmm_lapic *vcpu = ncpu->lapic;
	struct nvmm_machine *machine;
	int error;
	u_int pending;
	uint8_t vector;

	if (vcpu == NULL)
		return false;
	vmm_lapic_timer_check(vcpu);
	if (vcpu->delivery_pending)
		return false;
	pending = atomic_swap_int(&vcpu->nmi_pending, 0);
	if (pending != 0) {
		if (vcpu->machine->arch->inject_interrupt(vcpu->vcpu, 2) != 0)
			atomic_set_int(&vcpu->nmi_pending, pending);
		else
			vcpu->nmi_delivery_pending = true;
		return false;
	}
	if (vmm_lapic_accepts_pic(vcpu)) {
		if (!vcpu->machine->arch->interrupt_allowed(vcpu->vcpu)) {
			vcpu->machine->arch->request_interrupt_window(vcpu->vcpu);
			return false;
		}
		machine = vcpu->vcpu->machine;
		/* Retry on the next interrupt window without yielding here. */
		if (!lwkt_trytoken(&machine->token)) {
			vcpu->machine->arch->request_interrupt_window(vcpu->vcpu);
			return false;
		}
		error = vmm_pic_peek_locked(machine, &vector);
		if (error == 0)
			error = vcpu->machine->arch->inject_interrupt(vcpu->vcpu, vector);
		if (error == 0)
			error = vmm_pic_accept_locked(machine, &vector);
		if (error == 0)
			vcpu->delivery_pending = true;
		lwkt_reltoken(&machine->token);
		if (error != ENOENT)
			return false;
	}
	return vmm_lapic_enabled(vcpu);
}

static void
vmm_softirq_vcpu_enter(struct nvmm_cpu *ncpu)
{
	struct vmm_lapic *vcpu = ncpu->lapic;
	const struct vmm_softirq_arch *arch;
	uint8_t vector;
	bool level, masked;

	if (!vmm_lapic_prepare_entry(ncpu))
		return;
	vector = vmm_lapic_pending_intr(vcpu);
	if (vector == 0)
		return;
	arch = vcpu->machine->arch;
	masked = (vector >> 4) <= (vmm_lapic_load(vcpu, VMM_APIC_TPR) >> 4);
	if (masked || !arch->interrupt_allowed(ncpu)) {
		/* CR8 can change while IF is clear or in an interrupt shadow. */
		if (arch->request_tpr_window != NULL)
			arch->request_tpr_window(ncpu, vector >> 4);
		else if (!masked)
			arch->request_interrupt_window(ncpu);
		return;
	}
	/* Do not consume a level arriving during an edge injection. */
	level = (__atomic_load_n(&vcpu->level[vector / 64], __ATOMIC_ACQUIRE) &
	    (1UL << (vector % 64))) != 0;
	if (arch->inject_interrupt(ncpu, vector) == 0) {
		vmm_lapic_intr_accepted(vcpu, vector, level);
		vcpu->delivery_pending = true;
	}
}

static void
vmm_vmx_apicv_vcpu_enter(struct nvmm_cpu *ncpu)
{
	struct vmm_lapic *vcpu = ncpu->lapic;
	uint32_t *irr, *tmr, *isr;
	uint8_t vector = 0;
	bool ready;

	/*
	 * PIC and NMI injection may have to wait.  IRR must still reflect
	 * pending requests with IF clear; VMX gates delivery, not visibility.
	 */
	vmm_lapic_prepare_entry(ncpu);
	ready = vmm_lapic_enabled(vcpu);
	isr = (uint32_t *)((uint8_t *)vcpu->apic_page + VMM_APIC_ISR_BASE);
	tmr = (uint32_t *)((uint8_t *)vcpu->apic_page + VMM_APIC_TMR_BASE);
	/*
	 * Skip empty words without a locked operation. A concurrent sender
	 * either joins the exchange or sees an empty word and notifies us.
	 * Each 64-bit PIR word spans two 16-byte virtual APIC slots.
	 */
	irr = (uint32_t *)((uint8_t *)vcpu->apic_page + VMM_APIC_IRR_BASE);
	for (int i = 0; i < 4; ++i) {
		u_long bits = 0, blocked = 0;

		if (ready && __atomic_load_n(&vcpu->level[i],
		    __ATOMIC_ACQUIRE)) {
			/*
			 * Trap the old ISR's EOI, but keep its trigger mode.
			 * Only move the new level to IRR after it retires.
			 */
			u_long active = isr[i * 8] | ((u_long)isr[i * 8 + 4] << 32);
			u_long pending = __atomic_fetch_and(&vcpu->level[i],
			    active, __ATOMIC_ACQ_REL);

			blocked = pending & active;
			bits = pending & ~active;
			tmr[i * 8] |= (uint32_t)bits;
			tmr[i * 8 + 4] |= bits >> 32;
			vcpu->eoi_dirty |= 1U << i;
		}
		/* Refresh dirty EOI bitmaps even when the LAPIC is disabled. */
		if (vcpu->eoi_dirty & (1U << i)) {
			nvmm_vmx_vcpu_set_eoi_exit(i, blocked |
			    tmr[i * 8] | ((uint64_t)tmr[i * 8 + 4] << 32));
			vcpu->eoi_dirty &= ~(1U << i);
		}
		if (!ready)
			continue;
		if (__atomic_load_n(&vcpu->pir[i], __ATOMIC_ACQUIRE))
			bits |= __atomic_exchange_n(&vcpu->pir[i], 0,
			    __ATOMIC_ACQ_REL);
		if (bits == 0)
			continue;
		irr[i * 8] |= (uint32_t)bits;
		irr[i * 8 + 4] |= bits >> 32;
		vector = i * 64 + flsl(bits) - 1;
	}
	if (vector != 0)
		nvmm_vmx_vcpu_set_rvi(vector);
}

static void
vmm_lapic_vcpu_event_result(struct nvmm_cpu *ncpu,
    bool reinjected)
{
	struct vmm_lapic *vcpu = ncpu->lapic;

	if (vcpu == NULL || !vcpu->delivery_pending || reinjected)
		return;
	vcpu->delivery_pending = false;
}

/* The inner run loop still owns guest registers and may not switch. */
enum vmm_irq_exit
vmm_lapic_try_exit(struct nvmm_cpu *vcpu, uint64_t code, uint64_t info1,
    uint64_t info2)
{
	struct nvmm_machine *mach = vcpu->machine;
	bool handled;

	if (!lwkt_trytoken(&mach->lapic->token))
		return VMM_IRQ_DEFER;
	handled = mach->irqchip->vcpu_exit_locked(vcpu, code, info1, info2);
	lwkt_reltoken(&mach->lapic->token);
	return handled ? VMM_IRQ_HANDLED : VMM_IRQ_UNHANDLED;
}

/* Only after host state is restored. Never replay the guest instruction. */
int
vmm_lapic_complete_exit(struct nvmm_cpu *vcpu, uint64_t code, uint64_t info1,
    uint64_t info2, struct nvmm_vcpu_exit *exit)
{
	struct nvmm_machine *mach = vcpu->machine;
	bool handled;

	lwkt_gettoken(&mach->lapic->token);
	handled = mach->irqchip->vcpu_exit_locked(vcpu, code, info1, info2);
	lwkt_reltoken(&mach->lapic->token);
	if (!handled) {
		/* HLT already advanced RIP and supplied its fallback reason. */
		if (exit->reason != NVMM_VCPU_EXIT_HALTED) {
			exit->reason = NVMM_VCPU_EXIT_INVALID;
			exit->u.inv.hwcode = code;
		}
		return 0;
	}
	exit->reason = NVMM_VCPU_EXIT_NONE;
	return EINPROGRESS;
}

static enum vmm_irq_exit
vmm_softirq_vcpu_exit(struct nvmm_cpu *ncpu,
    uint64_t exitcode, uint64_t exitinfo1, uint64_t exitinfo2)
{
	struct vmm_lapic *vcpu = ncpu->lapic;

	if (vcpu != NULL && exitcode == vcpu->machine->arch->nmi_window_exitcode &&
	    vcpu->nmi_delivery_pending) {
		vcpu->nmi_delivery_pending = false;
		return VMM_IRQ_HANDLED;
	}
	(void)exitinfo1;
	(void)exitinfo2;
	return VMM_IRQ_UNHANDLED;
}

static bool
vmm_vmx_apicv_vcpu_exit_locked(struct nvmm_cpu *ncpu, uint64_t exitcode,
    uint64_t qualification, uint64_t unused __unused)
{
	struct vmm_lapic *vcpu = ncpu->lapic;
	uint32_t reg = qualification & 0xff0U;

	if (exitcode == VMM_VMX_EXIT_VEOI) {
		vmm_lapic_finish_eoi(vcpu, qualification & 0xffU);
		return true;
	}
	if (reg == VMM_APIC_ICR_LOW)
		return vmm_lapic_route_icr_locked(vcpu, vmm_lapic_load(vcpu, reg),
		    vmm_lapic_load(vcpu, VMM_APIC_ICR_HIGH));
	return vmm_lapic_write(vcpu, reg, vmm_lapic_load(vcpu, reg)) == 0;
}

static enum vmm_irq_exit
vmm_vmx_apicv_vcpu_exit(struct nvmm_cpu *ncpu,
    uint64_t exitcode, uint64_t exitinfo1, uint64_t exitinfo2)
{
	struct vmm_lapic *vcpu = ncpu->lapic;
	uint32_t reg;

	if (vcpu == NULL)
		return VMM_IRQ_UNHANDLED;
	if (exitcode == VMM_VMX_EXIT_APIC_ACCESS) {
		unsigned int type = (exitinfo1 >> 12) & 0xf;

		return type <= 1 && vmm_vmx_apicv_access(exitinfo1 & 0xfff,
		    type == 1) ? VMM_IRQ_HANDLED : VMM_IRQ_UNHANDLED;
	}
	if (exitcode == VMM_VMX_EXIT_APIC_WRITE) {
		/* VMX has already written the virtual-APIC page. */
		reg = exitinfo1 & 0xff0U;
		if (vmm_lapic_write_needs_token(vcpu, reg))
			return vmm_lapic_try_exit(ncpu, exitcode, exitinfo1, 0);
		if (reg == VMM_APIC_ICR_HIGH)
			return VMM_IRQ_HANDLED;
		return vmm_lapic_write(vcpu, reg, vmm_lapic_load(vcpu, reg)) == 0 ?
		    VMM_IRQ_HANDLED : VMM_IRQ_UNHANDLED;
	}
	if (exitcode == VMM_VMX_EXIT_VEOI) {
		uint8_t vector = exitinfo1 & 0xffU;

		/* Hardware removed ISR. Only a level EOI needs the IOAPIC. */
		reg = VMM_APIC_TMR_BASE + (vector / 32) * 16;
		if (vmm_lapic_load(vcpu, reg) & (1U << (vector % 32)))
			return vmm_lapic_try_exit(ncpu, exitcode, exitinfo1, 0);
		vcpu->eoi_dirty |= 1U << (vector / 64);
		return VMM_IRQ_HANDLED;
	}
	return vmm_softirq_vcpu_exit(ncpu, exitcode, exitinfo1, exitinfo2);
}

const struct vmm_interrupt_ops vmm_softirq_ops = {
	.machine_create = vmm_lapic_machine_create,
	.machine_reset = vmm_lapic_machine_reset,
	.machine_destroy = vmm_lapic_machine_destroy,
	.irq_raise_msi = vmm_lapic_irq_raise_msi,
	.irq_set = vmm_lapic_irq_set,
	.irq_raise_legacy = vmm_lapic_raise_legacy,
	.vcpu_create = vmm_lapic_vcpu_create,
	.vcpu_destroy = vmm_lapic_vcpu_destroy,
	.vcpu_reset = vmm_lapic_vcpu_reset,
	.vcpu_runnable = vmm_lapic_vcpu_runnable,
	.vcpu_enter = vmm_softirq_vcpu_enter,
	.vcpu_event_result = vmm_lapic_vcpu_event_result,
	.vcpu_mmio = vmm_lapic_vcpu_mmio,
	.vcpu_msr = vmm_lapic_vcpu_msr,
	.vcpu_exit = vmm_softirq_vcpu_exit,
};

const struct vmm_interrupt_ops vmm_vmx_apicv_ops = {
	.machine_create = vmm_lapic_hw_machine_create,
	.machine_reset = vmm_lapic_machine_reset,
	.machine_destroy = vmm_lapic_hw_machine_destroy,
	.irq_raise_msi = vmm_lapic_irq_raise_msi,
	.irq_set = vmm_lapic_irq_set,
	.irq_raise_legacy = vmm_lapic_raise_legacy,
	.vcpu_create = vmm_lapic_vcpu_create,
	.vcpu_destroy = vmm_lapic_vcpu_destroy,
	.vcpu_reset = vmm_lapic_vcpu_reset,
	.vcpu_runnable = vmm_lapic_vcpu_runnable,
	.vcpu_enter = vmm_vmx_apicv_vcpu_enter,
	.vcpu_event_result = vmm_lapic_vcpu_event_result,
	.vcpu_mmio = vmm_lapic_vcpu_mmio,
	.vcpu_msr = vmm_lapic_vcpu_msr,
	.vcpu_exit = vmm_vmx_apicv_vcpu_exit,
	.vcpu_exit_locked = vmm_vmx_apicv_vcpu_exit_locked,
};

const struct vmm_interrupt_ops vmm_svm_avic_ops = {
	.machine_create = vmm_svm_avic_machine_create,
	.machine_reset = vmm_lapic_machine_reset,
	.machine_destroy = vmm_lapic_hw_machine_destroy,
	.irq_raise_msi = vmm_lapic_irq_raise_msi,
	.irq_set = vmm_lapic_irq_set,
	.irq_raise_legacy = vmm_lapic_raise_legacy,
	.vcpu_create = vmm_lapic_vcpu_create,
	.vcpu_destroy = vmm_lapic_vcpu_destroy,
	.vcpu_reset = vmm_lapic_vcpu_reset,
	.vcpu_prepare = vmm_svm_avic_vcpu_prepare,
	.vcpu_runnable = vmm_lapic_vcpu_runnable,
	.vcpu_enter = vmm_svm_avic_vcpu_enter,
	.vcpu_leave = vmm_svm_avic_vcpu_leave,
	.vcpu_event_result = vmm_lapic_vcpu_event_result,
	.vcpu_mmio = vmm_lapic_vcpu_mmio,
	.vcpu_msr = vmm_lapic_vcpu_msr,
	.vcpu_exit = vmm_svm_avic_vcpu_exit,
	.vcpu_exit_locked = vmm_svm_avic_vcpu_exit_locked,
};
