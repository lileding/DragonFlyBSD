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
 * The MADT describes the distributor, CPU interfaces and MSI frame.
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
#include <machine/globaldata.h>
#include <machine/smp.h>
#include <sys/spinlock2.h>
#include <contrib/dev/acpica/source/include/acpi.h>
#include <machine/vmparam.h>

/* Forward declaration for timer interrupt handler */
extern void arm64_timer_intr(void *);

/* Pointers to GIC registers via DMAP */
static volatile uint32_t *gic_dist;
static volatile uint32_t *gic_cpu;

static int gic_timer_irq;

/* IRQs masked in critical sections are replayed by gic_splz() on exit. */
static uint64_t gic_ipending[GIC_MAX_CPUS][howmany(GIC_MAX_IRQS, 64)];
static uint8_t gic_target[GIC_MAX_CPUS];
static struct spinlock gic_msi_lock;

/* Each allocated SPI records its MSI group base.  Zero means free. */
static vm_paddr_t gic_msi_addr;
static int gic_msi_first, gic_msi_end;
static uint16_t gic_msi_base[GIC_MAX_IRQS];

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
 * The MADT may override the SPI range advertised by MSI_TYPER.
 * Configure the frame's SPIs while the distributor is disabled.
 */
static void
gic_v2m_init(const ACPI_MADT_GENERIC_MSI_FRAME *frame)
{
	uint32_t first, count, reg, val;
	vm_paddr_t base = frame->BaseAddress;

	if (base == 0 || (base & PAGE_MASK))
		goto invalid;
	if (frame->Flags & ACPI_MADT_OVERRIDE_SPI_VALUES) {
		first = frame->SpiBase;
		count = frame->SpiCount;
	} else {
		volatile uint32_t *regs;

		if (!PHYS_IN_DMAP(base))
			goto invalid;
		regs = (volatile uint32_t *)PHYS_TO_DMAP(base);
		val = regs[GICV2M_MSI_TYPER / 4];
		first = (val >> 16) & 0x3ff;
		count = val & 0x3ff;
	}
	if (first < GIC_FIRST_SPI || count == 0 ||
	    first + count > GIC_MAX_IRQS ||
	    first + count > 32 * ((gic_dist_read(GICD_TYPER) & 31) + 1))
		goto invalid;

	gic_msi_addr = base + GICV2M_MSI_SETSPI_NS;
	gic_msi_first = first;
	gic_msi_end = first + count;
	for (int irq = gic_msi_first; irq < gic_msi_end; irq++) {
		gic_disable_irq(irq);
		reg = GICD_ICFGR(irq / 16);
		val = gic_dist_read(reg);
		/* The frame pulses each SPI, so select edge triggering. */
		gic_dist_write(reg, val | (2U << (2 * (irq % 16))));
		gic_dist_write(GICD_ICPENDR(irq / 32), 1U << (irq % 32));
	}
	kprintf("GICv2m: frame=%#lx SPI %d-%d\n", base, gic_msi_first,
	    gic_msi_end - 1);
	return;
invalid:
	kprintf("GICv2m: invalid MSI frame at %#lx\n", base);
}

/*
 * Initialize the GIC.
 *
 * Must be called after DMAP is set up but before timer registration.
 */
int
gic_init(const ACPI_TABLE_MADT *madt, int timer_irq, uint64_t *mpidrs)
{
	const ACPI_SUBTABLE_HEADER *entry;
	const ACPI_MADT_GENERIC_DISTRIBUTOR *dist;
	const ACPI_MADT_GENERIC_INTERRUPT *cpu;
	const ACPI_MADT_GENERIC_MSI_FRAME *frame = NULL;
	const uint8_t *next;
	size_t remaining;
	uint64_t mpidr;
	vm_paddr_t dist_base = 0, cpu_base = 0;
	int i, count = 1;

	if (madt == NULL || madt->Header.Length < sizeof(*madt))
		panic("GIC: missing or truncated MADT");
	__asm __volatile("mrs %0, mpidr_el1" : "=r" (mpidr));
	mpidrs[0] = mpidr & MPIDR_AFFINITY_MASK;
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
		case ACPI_MADT_TYPE_GENERIC_MSI_FRAME:
			if (entry->Length < sizeof(*frame))
				panic("GIC: truncated MADT MSI frame");
			if (frame == NULL)
				frame = (const ACPI_MADT_GENERIC_MSI_FRAME *)entry;
			break;
		case ACPI_MADT_TYPE_GENERIC_INTERRUPT:
			cpu = (const ACPI_MADT_GENERIC_INTERRUPT *)entry;
			if (entry->Length < offsetof(ACPI_MADT_GENERIC_INTERRUPT,
			    ArmMpidr) + sizeof(cpu->ArmMpidr))
				panic("GIC: truncated MADT CPU interface");
			if ((cpu->Flags & ACPI_MADT_ENABLED) == 0)
				break;
			if (cpu->ArmMpidr == mpidrs[0]) {
				cpu_base = cpu->BaseAddress;
				break;
			}
			for (i = 1; i < count; ++i) {
				if (mpidrs[i] == cpu->ArmMpidr)
					panic("GIC: duplicate MADT MPIDR");
			}
			if (count == GIC_MAX_CPUS)
				panic("GIC: too many CPUs for GICv2");
			mpidrs[count++] = cpu->ArmMpidr;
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
	spin_init(&gic_msi_lock, "gic-msi");
	if (frame != NULL)
		gic_v2m_init(frame);
	gic_init_cpu();

	/* Default SPIs to CPU0 until PCI assigns an MSI or MSI-X vector. */
	if (count > 1) {
		for (i = GIC_FIRST_SPI; i < GIC_MAX_IRQS; i += 4)
			gic_dist_write(GICD_ITARGETSR(i),
			    gic_target[0] * 0x01010101U);
	}
	gic_dist_write(GICD_CTLR, GICD_CTLR_ENABLE);
	kprintf("GIC: initialized\n");
	return (count);
}

/* SGI/PPI state and the CPU interface are banked on GICv2. */
void
gic_init_cpu(void)
{
	int i;

	gic_target[mycpuid] = gic_dist_read(GICD_ITARGETSR(0)) & 0xff;
	for (i = 0; i < GIC_FIRST_SPI; i += 4)
		gic_dist_write(GICD_IPRIORITYR(i), 0x80808080);
	gic_dist_write(GICD_ICENABLER(0), 0xffff0000);
	gic_cpu_write(GICC_PMR, 0xff);
	gic_cpu_write(GICC_CTLR, GICC_CTLR_ENABLE);
}

void
gic_send_ipi(int cpu, int sgi)
{
	__asm __volatile("dsb ishst" ::: "memory");
	gic_dist_write(GICD_SGIR, (gic_target[cpu] << 16) | sgi);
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
 * MSI encodes the vector in the low bits of the message data.  Align
 * the absolute SPI number, not the offset from the start of the frame.
 * SPIs share a single vector space regardless of PCI CPU preference.
 */
int
gic_msi_alloc(int intrs[], int count, int cpuid)
{
	volatile uint8_t *dist = (volatile uint8_t *)gic_dist;
	int base, i;

	if (gic_msi_addr == 0)
		return (EOPNOTSUPP);
	if (cpuid < 0 || cpuid >= ncpus ||
	    count < 1 || count > 32 || !powerof2(count))
		return (EINVAL);

	spin_lock(&gic_msi_lock);
	for (base = roundup2(gic_msi_first, count);
	    base + count <= gic_msi_end; base += count) {
		for (i = 0; i < count; i++) {
			if (gic_msi_base[base + i])
				break;
		}
		if (i != count)
			continue;
		for (i = 0; i < count; i++) {
			if (ncpus > 1)
				dist[GICD_ITARGETSR(base + i)] = gic_target[cpuid];
			gic_msi_base[base + i] = base;
			intrs[i] = base + i;
		}
		spin_unlock(&gic_msi_lock);
		return (0);
	}
	spin_unlock(&gic_msi_lock);
	return (EMSGSIZE);
}

void
gic_msi_release(const int intrs[], int count, int cpuid)
{
	spin_lock(&gic_msi_lock);
	for (int i = 0; i < count; i++) {
		int irq = intrs[i];

		KKASSERT(irq >= gic_msi_first && irq < gic_msi_end);
		KKASSERT(gic_msi_base[irq] == intrs[0]);
		gic_disable_irq(irq);
		gic_dist_write(GICD_ICPENDR(irq / 32), 1U << (irq % 32));
		atomic_clear_long(&gic_ipending[cpuid][irq / 64],
		    1UL << (irq % 64));
		gic_msi_base[irq] = 0;
	}
	spin_unlock(&gic_msi_lock);
}

void
gic_msi_map(int intr, uint64_t *addr, uint32_t *data, int cpuid __unused)
{
	KKASSERT(intr >= gic_msi_first && intr < gic_msi_end);
	KKASSERT(gic_msi_base[intr] != 0);
	*addr = gic_msi_addr;
	*data = gic_msi_base[intr];
}

int
gic_msix_alloc(int *intr, int cpuid)
{
	return (gic_msi_alloc(intr, 1, cpuid));
}

void
gic_msix_release(int intr, int cpuid)
{
	gic_msi_release(&intr, 1, cpuid);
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

	if (irq == GIC_SGI_IPIQ) {
		++gd->gd_intr_nesting_level;
		atomic_swap_int(&gd->gd_npoll, 0);
		lwkt_process_ipiq();
		--gd->gd_intr_nesting_level;
		return;
	}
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
	uint32_t iar;
	int irq;

	/* Preserve the source CPU bits when acknowledging an SGI. */
	iar = gic_cpu_read(GICC_IAR);
	irq = iar & 0x3ff;
	if (irq >= GIC_SPURIOUS_IRQ - 3)
		return;
	if (irq >= GIC_FIRST_PPI && irq < GIC_MAX_IRQS)
		gic_disable_irq(irq);
	gic_cpu_write(GICC_EOIR, iar);
	if (irq == GIC_SGI_STOP) {
		arm64_stop_cpu();
		return;
	}
	if (irq >= GIC_MAX_IRQS ||
	    (irq < GIC_FIRST_PPI && irq != GIC_SGI_IPIQ)) {
		kprintf("GIC: unexpected IRQ %d\n", irq);
		return;
	}

	if (td->td_critcount || td->td_nest_count) {
		if (irq == GIC_SGI_IPIQ) {
			atomic_set_int(&gd->gd_reqflags, RQF_IPIQ);
		} else {
			atomic_set_long(&gic_ipending[gd->gd_cpuid][irq / 64],
			    1UL << (irq % 64));
			atomic_set_int(&gd->gd_reqflags, RQF_INTPEND);
		}
		return;
	}

	++td->td_critcount;
	gic_run_intr(irq, frame);
	--td->td_critcount;
}

/*
 * Run deferred hardware and software interrupts.  Called by splz()
 * outside of critical sections.
 */
void
gic_splz(void)
{
	globaldata_t gd = mycpu;
	thread_t td = gd->gd_curthread;
	register_t daif;
	u_int pending;
	uint64_t bits;
	int bit, i, irq;

	daif = intr_disable();
	while (gd->gd_reqflags & (RQF_IPIQ | RQF_INTPEND)) {
		if (gd->gd_reqflags & RQF_IPIQ) {
			atomic_clear_int(&gd->gd_reqflags, RQF_IPIQ);
			++td->td_critcount;
			gic_run_intr(GIC_SGI_IPIQ, NULL);
			--td->td_critcount;
		}
		atomic_clear_int(&gd->gd_reqflags, RQF_INTPEND);
		for (i = 0; i < (int)nitems(gic_ipending[0]); ++i) {
			bits = atomic_readandclear_long(
			    &gic_ipending[gd->gd_cpuid][i]);
			while (bits != 0) {
				bit = __builtin_ctzl(bits);
				bits &= bits - 1;
				irq = i * 64 + bit;
				++td->td_critcount;
				gic_run_intr(irq, NULL);
				--td->td_critcount;
			}
		}
		pending = atomic_readandclear_int(&mdcpu->gd_spending);
		while (pending != 0) {
			bit = __builtin_ctz(pending);
			pending &= pending - 1;
			++td->td_critcount;
			sched_ithd_soft(FIRST_SOFTINT + bit);
			--td->td_critcount;
		}
	}
	intr_restore(daif);
}
