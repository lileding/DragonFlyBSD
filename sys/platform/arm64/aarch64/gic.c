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
 * It uses hard-coded addresses for QEMU virt and does not do dynamic
 * discovery via FDT or ACPI.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/serialize.h>

#include <sys/thread.h>

#include <machine/atomic.h>
#include <machine/cpufunc.h>
#include <machine/frame.h>
#include <machine/gic.h>
#include <machine/vmparam.h>

/* Forward declaration for timer interrupt handler */
extern void arm64_timer_intr(void *);

/* Pointers to GIC registers via DMAP */
static volatile uint32_t *gic_dist;
static volatile uint32_t *gic_cpu;

/* Track initialization state */
static int gic_initialized;

/*
 * Interrupt handler registration.
 * Simple array-based storage for registered handlers.
 * Maximum 128 SPIs (IRQs 32-159) plus 32 SGI/PPI (0-31).
 */
#define GIC_MAX_IRQS	160

struct gic_irq_entry {
	gic_intr_handler_t	handler;
	void			*arg;
	lwkt_serialize_t	serializer;
	int			irq;
	int			in_use;
};

static struct gic_irq_entry gic_handlers[GIC_MAX_IRQS];

static MALLOC_DEFINE(M_GIC, "gic", "GIC interrupt handlers");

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

/*
 * Initialize the GIC.
 *
 * Must be called after DMAP is set up but before timer registration.
 */
void
gic_init(void)
{
	int i;

	if (gic_initialized)
		return;

	/*
	 * Map GIC registers via DMAP.
	 * GIC is at fixed addresses on QEMU virt machine.
	 */
	gic_dist = (volatile uint32_t *)PHYS_TO_DMAP(GIC_DIST_BASE);
	gic_cpu = (volatile uint32_t *)PHYS_TO_DMAP(GIC_CPU_BASE);

	kprintf("GIC: mapping dist=%p cpu=%p\n",
	    (void *)(uintptr_t)gic_dist, (void *)(uintptr_t)gic_cpu);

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
 * Register an interrupt handler for the given IRQ.
 * Returns a handle that must be passed to gic_unregister_irq().
 */
struct gic_irq_entry *
gic_register_irq(int irq, gic_intr_handler_t handler, void *arg,
    lwkt_serialize_t serializer)
{
	struct gic_irq_entry *entry;

	if (irq < 0 || irq >= GIC_MAX_IRQS)
		return NULL;

	entry = &gic_handlers[irq];

	if (entry->in_use) {
		kprintf("GIC: IRQ %d already registered\n", irq);
		return NULL;
	}

	entry->handler = handler;
	entry->arg = arg;
	entry->serializer = serializer;
	entry->irq = irq;
	entry->in_use = 1;

	/* Enable the IRQ in the GIC */
	gic_enable_irq(irq);

	kprintf("GIC: registered handler for IRQ %d\n", irq);
	return entry;
}

/*
 * Unregister an interrupt handler.
 */
void
gic_unregister_irq(struct gic_irq_entry *entry)
{
	if (entry == NULL || !entry->in_use)
		return;

	/* Disable the IRQ in the GIC */
	gic_disable_irq(entry->irq);

	kprintf("GIC: unregistered handler for IRQ %d\n", entry->irq);

	entry->handler = NULL;
	entry->arg = NULL;
	entry->serializer = NULL;
	entry->in_use = 0;
}

/*
 * Interrupts taken while the current thread is in a critical section
 * cannot run their handler there.  As on x86 the source is masked and
 * marked pending (RQF_INTPEND), and splz() runs it when the critical
 * section ends.  One cpu for now, so one pending set.
 */
static uint64_t gic_ipending[howmany(GIC_MAX_IRQS, 64)];

/*
 * Run the handler for an acknowledged interrupt.  Called in a critical
 * section with interrupts masked; frame is NULL when splz() replays a
 * deferred interrupt.
 */
static void
gic_dispatch(int irq, struct trapframe *frame)
{
	struct gic_irq_entry *entry;

	if (irq == GIC_VIRT_TIMER_IRQ) {
		arm64_timer_intr(frame);
	} else if (irq < GIC_MAX_IRQS && gic_handlers[irq].in_use) {
		entry = &gic_handlers[irq];
		if (entry->serializer)
			lwkt_serialize_enter(entry->serializer);
		entry->handler(entry->arg);
		if (entry->serializer)
			lwkt_serialize_exit(entry->serializer);
	} else {
		kprintf("GIC: unexpected IRQ %d\n", irq);
	}
}

/*
 * IRQ exception, from exception.S with the interrupted context's frame
 * and interrupts masked.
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

	if (td->td_critcount || td->td_nest_count) {
		gic_disable_irq(irq);
		gic_ipending[irq / 64] |= 1UL << (irq % 64);
		atomic_set_int(&gd->gd_reqflags, RQF_INTPEND);
		gic_eoi(irq);
		return;
	}

	++td->td_critcount;
	++gd->gd_intr_nesting_level;
	gic_dispatch(irq, frame);
	--gd->gd_intr_nesting_level;
	--td->td_critcount;
	gic_eoi(irq);
}

/*
 * Run the interrupts deferred by arm64_irq_handler(), then unmask them.
 * Called by splz() outside of critical sections.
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
				++gd->gd_intr_nesting_level;
				gic_dispatch(irq, NULL);
				--gd->gd_intr_nesting_level;
				--td->td_critcount;
				gic_enable_irq(irq);
			}
		}
	}
	intr_restore(daif);
}
