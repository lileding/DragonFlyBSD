/*
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 *
 * This code is derived from software contributed to The DragonFly Project
 * by Matthew Dillon <dillon@backplane.com>
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 * 3. Neither the name of The DragonFly Project nor the names of its
 *    contributors may be used to endorse or promote products derived
 *    from this software without specific, prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE
 * COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT
 * OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*
 * Minimal ARM GICv2 driver for QEMU virt machine.
 *
 * This is a bare-minimum driver that handles timer and device interrupts.
 * The MADT describes the distributor and the boot CPU interface.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/serialize.h>

#include <sys/interrupt.h>
#include <sys/thread.h>

#include <machine/atomic.h>
#include <machine/cpufunc.h>
#include <machine/frame.h>
#include <machine/gic.h>
#include <contrib/dev/acpica/source/include/acpi.h>
#include <machine/vmparam.h>

/* Forward declaration for timer interrupt handler */
extern void arm64_timer_intr(void *);

/* Pointers to GIC registers via DMAP */
static volatile uint32_t *gic_dist;
static volatile uint32_t *gic_cpu;

/* Track initialization state */
static int gic_initialized;
static int gic_timer_irq;

int	ithread_fast_handler(struct intrframe *frame);	/* kern_intr.c */

/*
 * Register access functions
 */
static __inline uint32_t
gic_dist_read(uint32_t reg)
{
	return gic_dist[reg / 4];
}

static __inline void
gic_dist_write(uint32_t reg, uint32_t val)
{
	gic_dist[reg / 4] = val;
}

static __inline uint32_t
gic_cpu_read(uint32_t reg)
{
	return gic_cpu[reg / 4];
}

static __inline void
gic_cpu_write(uint32_t reg, uint32_t val)
{
	gic_cpu[reg / 4] = val;
}

/* Only MPIDR_EL1 Aff3 and Aff2:Aff0 identify the boot CPU. */
#define MPIDR_AFFINITY_MASK 0xff00ffffffULL

static volatile uint32_t *
gic_map_registers(vm_paddr_t base, const char *name)
{
	/* All registers used by this driver are in the first 4 KB. */
	if (base == 0 || (base & PAGE_MASK) || !PHYS_IN_DMAP(base) ||
	    PAGE_SIZE > dmap_phys_max - base)
		panic("GIC: missing or invalid MADT %s base %#lx", name, base);
	return ((volatile uint32_t *)PHYS_TO_DMAP(base));
}

/*
 * Initialize the GIC.
 *
 * Must be called after DMAP is set up but before timer registration.
 */
void
gic_init(const ACPI_TABLE_MADT *madt, int timer_irq)
{
	const ACPI_SUBTABLE_HEADER *entry;
	const ACPI_MADT_GENERIC_DISTRIBUTOR *dist;
	const ACPI_MADT_GENERIC_INTERRUPT *cpu;
	const uint8_t *next;
	size_t remaining;
	uint64_t mpidr;
	vm_paddr_t dist_base = 0, cpu_base = 0;
	int i;

	if (gic_initialized)
		return;

	if (madt == NULL || madt->Header.Length < sizeof(*madt))
		panic("GIC: missing or truncated MADT");
	__asm __volatile("mrs %0, mpidr_el1" : "=r" (mpidr));
	next = (const uint8_t *)(madt + 1);
	remaining = madt->Header.Length - sizeof(*madt);
	while (remaining != 0) {
		entry = (const ACPI_SUBTABLE_HEADER *)next;
		if (remaining < sizeof(*entry) || entry->Length < sizeof(*entry) ||
		    entry->Length > remaining)
			panic("GIC: invalid MADT subtable length");
		switch (entry->Type) {
		case ACPI_MADT_TYPE_GENERIC_DISTRIBUTOR:
			dist = (const ACPI_MADT_GENERIC_DISTRIBUTOR *)entry;
			if (entry->Length < offsetof(ACPI_MADT_GENERIC_DISTRIBUTOR,
			    Version) + sizeof(dist->Version))
				panic("GIC: truncated MADT distributor");
			if (dist->Version != ACPI_MADT_GIC_VERSION_V2)
				panic("GIC: unsupported MADT GIC version %u",
				    dist->Version);
			dist_base = dist->BaseAddress;
			break;
		case ACPI_MADT_TYPE_GENERIC_INTERRUPT:
			cpu = (const ACPI_MADT_GENERIC_INTERRUPT *)entry;
			if (entry->Length < offsetof(ACPI_MADT_GENERIC_INTERRUPT,
			    ArmMpidr) + sizeof(cpu->ArmMpidr))
				panic("GIC: truncated MADT CPU interface");
			if ((cpu->Flags & ACPI_MADT_ENABLED) &&
			    cpu->ArmMpidr == (mpidr & MPIDR_AFFINITY_MASK))
				cpu_base = cpu->BaseAddress;
			break;
		}
		next += entry->Length;
		remaining -= entry->Length;
	}

	gic_dist = gic_map_registers(dist_base, "distributor");
	gic_cpu = gic_map_registers(cpu_base, "CPU interface");
	kprintf("GIC: MADT dist=%#lx cpu=%#lx\n", dist_base, cpu_base);

	if (timer_irq < 0)
		panic("GIC: missing GTDT virtual timer IRQ");
	gic_timer_irq = timer_irq;
	kprintf("GIC: GTDT virtual timer IRQ %d\n", gic_timer_irq);

	/*
	 * Disable distributor while configuring.
	 */
	gic_dist_write(GICD_CTLR, 0);

	/*
	 * Set all PPI/SGI priorities to middle (128).
	 * PPIs are IRQs 16-31, SGIs are 0-15 (first 32 IRQs).
	 */
	for (i = 0; i < 32; i += 4) {
		gic_dist_write(GICD_IPRIORITYR(i), 0x80808080);
	}

	/*
	 * Disable all PPIs/SGIs initially.
	 */
	gic_dist_write(GICD_ICENABLER(0), 0xffffffff);

	/*
	 * Enable distributor.
	 */
	gic_dist_write(GICD_CTLR, GICD_CTLR_ENABLE);

	/*
	 * CPU interface setup:
	 * - Set priority mask to allow all priorities (0xFF)
	 * - Enable CPU interface
	 */
	gic_cpu_write(GICC_PMR, 0xFF);
	gic_cpu_write(GICC_CTLR, GICC_CTLR_ENABLE);

	gic_initialized = 1;
	kprintf("GIC: initialized\n");
}

/*
 * Enable a specific IRQ.
 */
void
gic_enable_irq(int irq)
{
	uint32_t reg = irq / 32;
	uint32_t bit = 1U << (irq % 32);

	gic_dist_write(GICD_ISENABLER(reg), bit);
}

void
gic_enable_timer_irq(void)
{
	gic_enable_irq(gic_timer_irq);
}

/*
 * Disable a specific IRQ.
 */
void
gic_disable_irq(int irq)
{
	uint32_t reg = irq / 32;
	uint32_t bit = 1U << (irq % 32);

	gic_dist_write(GICD_ICENABLER(reg), bit);
}

/*
 * Acknowledge and get the current interrupt number.
 * Returns GIC_SPURIOUS_IRQ (1023) if no interrupt pending.
 */
int
gic_get_irq(void)
{
	uint32_t iar;

	iar = gic_cpu_read(GICC_IAR);
	return iar & 0x3FF;	/* IRQ number is bottom 10 bits */
}

/*
 * Signal End of Interrupt.
 */
void
gic_eoi(int irq)
{
	gic_cpu_write(GICC_EOIR, irq);
}

/*
 * MachIntrABI hooks: kern_intr.c enables a source when the first handler
 * is registered and re-enables it when its interrupt thread is done.
 */
void
gic_intr_setup(int irq, int flags __unused)
{
	gic_enable_irq(irq);
}

void
gic_intr_teardown(int irq)
{
	gic_disable_irq(irq);
}

/*
 * Interrupts taken while the current thread is in a critical section
 * cannot run their handler there.  As on x86 the source is masked and
 * marked pending (RQF_INTPEND), and splz() runs it when the critical
 * section ends.  One cpu for now, so one pending set.
 */
static uint64_t gic_ipending[howmany(GIC_MAX_IRQS, 64)];

/*
 * Run an acknowledged, masked interrupt, in a critical section with
 * interrupts masked; frame is NULL when splz() replays a deferred one.
 *
 * The timer is handled here.  Device interrupts go to kern_intr.c, as on
 * x86: ithread_fast_handler() runs fast handlers and schedules the
 * interrupt thread for the others, since driver handlers may take tokens
 * or block and must not run in interrupt context.  The source stays
 * masked while an interrupt thread owns it; the thread unmasks it through
 * machintr_intr_enable() when done.
 */
static void
gic_run_intr(int irq, struct trapframe *frame)
{
	globaldata_t gd = mycpu;
	struct intrframe ifr;

	if (irq == gic_timer_irq) {
		++gd->gd_intr_nesting_level;
		arm64_timer_intr(frame);
		--gd->gd_intr_nesting_level;
		gic_enable_irq(irq);
		return;
	}

	if (frame != NULL)
		bcopy(frame, &ifr, sizeof(*frame));
	else
		bzero(&ifr, sizeof(ifr));
	ifr.if_vec = irq;
	if (ithread_fast_handler(&ifr) == 0)
		gic_enable_irq(irq);
}

/*
 * IRQ exception, from exception.S with the interrupted context's frame
 * and interrupts masked.  The source is masked and the interrupt
 * acknowledged first; if the current thread is in a critical section it
 * is left pending for splz().
 */
void
arm64_irq_handler(struct trapframe *frame)
{
	globaldata_t gd = mycpu;
	thread_t td = gd->gd_curthread;
	int irq;

	/* Reading GICC_IAR acknowledges the interrupt */
	irq = gic_get_irq();
	if (irq == GIC_SPURIOUS_IRQ)
		return;
	if (irq >= GIC_MAX_IRQS) {
		kprintf("GIC: IRQ %d out of range\n", irq);
		gic_eoi(irq);
		return;
	}
	gic_disable_irq(irq);
	gic_eoi(irq);

	if (td->td_critcount || td->td_nest_count) {
		gic_ipending[irq / 64] |= 1UL << (irq % 64);
		atomic_set_int(&gd->gd_reqflags, RQF_INTPEND);
		return;
	}

	++td->td_critcount;
	gic_run_intr(irq, frame);
	--td->td_critcount;
}

/*
 * Run the interrupts deferred by arm64_irq_handler().  Called by splz()
 * outside of critical sections.
 */
void
gic_splz(void)
{
	globaldata_t gd = mycpu;
	thread_t td = gd->gd_curthread;
	register_t daif;
	int bit, i, irq;

	daif = intr_disable();
	while (gd->gd_reqflags & RQF_INTPEND) {
		atomic_clear_int(&gd->gd_reqflags, RQF_INTPEND);
		for (i = 0; i < (int)nitems(gic_ipending); ++i) {
			while (gic_ipending[i] != 0) {
				bit = __builtin_ctzl(gic_ipending[i]);
				gic_ipending[i] &= ~(1UL << bit);
				irq = i * 64 + bit;

				++td->td_critcount;
				gic_run_intr(irq, NULL);
				--td->td_critcount;
			}
		}
	}
	intr_restore(daif);
}
