/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2013 Tycho Nightingale <tycho.nightingale@pluribusnetworks.com>
 * Copyright (c) 2013 Neel Natu <neel@freebsd.org>
 * All rights reserved.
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

/* Adapted from FreeBSD sys/amd64/vmm/io/vioapic.c. */
#include <sys/param.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <machine_base/apic/apicreg.h>

#include "vmm_ioapic.h"

#define RTBL_RO_BITS		((uint64_t)(IOART_REM_IRR | IOART_DELIVS))

static void
vmm_ioapic_send_intr(struct vmm_ioapic *ioapic, int pin)
{
	uint64_t entry = ioapic->rtbl[pin].reg;

	if (entry & (IOART_INTMASK | IOART_REM_IRR))
		return;
	/* The existing LAPIC backends accept fixed device vectors only. */
	if ((entry & IOART_DELMOD) != IOART_DELFIXED ||
	    (entry & IOART_INTVEC) < 32)
		return;
	if (ioapic->deliver(ioapic, pin, entry) && (entry & IOART_TRGRLVL)) {
		/* The guest can reroute the pin before acknowledging this IRQ. */
		ioapic->rtbl[pin].remote_vector = entry & IOART_INTVEC;
		ioapic->rtbl[pin].reg |= IOART_REM_IRR;
		__atomic_store_n(&ioapic->pending_eoi,
		    ioapic->pending_eoi | (1U << pin), __ATOMIC_RELEASE);
	}
}

int
vmm_ioapic_set_irq(struct vmm_ioapic *ioapic, uint32_t pin, bool level)
{
	if (pin >= VMM_IOAPIC_PINS)
		return EINVAL;

	/* NVMM supplies the aggregate level, not paired source counts. */
	if (ioapic->rtbl[pin].asserted != level) {
		ioapic->rtbl[pin].asserted = level;
		if (level)
			vmm_ioapic_send_intr(ioapic, pin);
	}
	return 0;
}

static uint32_t
vmm_ioapic_read(struct vmm_ioapic *ioapic)
{
	int regnum, pin, rshift;

	regnum = ioapic->ioregsel;
	switch (regnum) {
	case IOAPIC_ID:
		return (ioapic->id);
	case IOAPIC_VER:
		return (((VMM_IOAPIC_PINS - 1) << MAXREDIRSHIFT) | 0x11);
	case IOAPIC_ARB:
		return (ioapic->id);
	default:
		break;
	}

	/* redirection table entries */
	if (regnum >= IOAPIC_REDTBL &&
	    regnum < IOAPIC_REDTBL + VMM_IOAPIC_PINS * 2) {
		pin = (regnum - IOAPIC_REDTBL) / 2;
		if ((regnum - IOAPIC_REDTBL) % 2)
			rshift = 32;
		else
			rshift = 0;

		return (ioapic->rtbl[pin].reg >> rshift);
	}

	return (0);
}

static void
vmm_ioapic_clear_irr(struct vmm_ioapic *ioapic, unsigned int pin)
{
	ioapic->rtbl[pin].reg &= ~IOART_REM_IRR;
	__atomic_store_n(&ioapic->pending_eoi,
	    ioapic->pending_eoi & ~(1U << pin), __ATOMIC_RELEASE);
}

static void
vmm_ioapic_write(struct vmm_ioapic *ioapic, uint32_t data)
{
	uint64_t data64, mask64;
	int regnum, pin, lshift;

	regnum = ioapic->ioregsel;
	switch (regnum) {
	case IOAPIC_ID:
		ioapic->id = data & 0x0f000000U;
		break;
	case IOAPIC_VER:
	case IOAPIC_ARB:
		/* readonly */
		break;
	default:
		break;
	}

	/* redirection table entries */
	if (regnum >= IOAPIC_REDTBL &&
	    regnum < IOAPIC_REDTBL + VMM_IOAPIC_PINS * 2) {
		pin = (regnum - IOAPIC_REDTBL) / 2;
		if ((regnum - IOAPIC_REDTBL) % 2)
			lshift = 32;
		else
			lshift = 0;

		data64 = (uint64_t)data << lshift;
		mask64 = (uint64_t)0xffffffff << lshift;
		ioapic->rtbl[pin].reg &= ~mask64 | RTBL_RO_BITS;
		ioapic->rtbl[pin].reg |= data64 & ~RTBL_RO_BITS;

		/*
		 * Switching from level to edge triggering will clear the IRR
		 * bit. This is what FreeBSD will do in order to EOI an
		 * interrupt when the IO-APIC doesn't support targeted EOI (see
		 * _ioapic_eoi_source).
		 */
		if ((ioapic->rtbl[pin].reg & IOART_TRGRMOD) == IOART_TRGREDG)
			vmm_ioapic_clear_irr(ioapic, pin);

		/* Only an asserted level can fire on a table write. */
		if ((ioapic->rtbl[pin].reg & IOART_TRGRLVL) != 0 &&
		    ioapic->rtbl[pin].asserted)
			vmm_ioapic_send_intr(ioapic, pin);
	}
}

int
vmm_ioapic_mmio(struct vmm_ioapic *ioapic, uint64_t gpa, bool write,
    uint32_t *value)
{
	switch (gpa) {
	case DEFAULT_IO_APIC_BASE:
		if (write)
			ioapic->ioregsel = *value & 0xff;
		else
			*value = ioapic->ioregsel;
		break;
	case DEFAULT_IO_APIC_BASE + IOAPIC_WINDOW:
		if (write)
			vmm_ioapic_write(ioapic, *value);
		else
			*value = vmm_ioapic_read(ioapic);
		break;
	default:
		return ENOENT;
	}
	return 0;
}

bool
vmm_ioapic_eoi_pin(struct vmm_ioapic *ioapic, unsigned int pin)
{
	if (pin >= VMM_IOAPIC_PINS ||
	    (ioapic->rtbl[pin].reg & IOART_REM_IRR) == 0)
		return false;
	vmm_ioapic_clear_irr(ioapic, pin);
	if (ioapic->rtbl[pin].asserted)
		vmm_ioapic_send_intr(ioapic, pin);
	return (ioapic->rtbl[pin].reg & IOART_REM_IRR) != 0;
}

void
vmm_ioapic_eoi(struct vmm_ioapic *ioapic, uint8_t vector)
{
	uint32_t pins;
	unsigned int pin;

	/* Do not revisit pins reasserted during this EOI. */
	for (pins = ioapic->pending_eoi; pins; pins &= pins - 1) {
		pin = __builtin_ctz(pins);
		if (ioapic->rtbl[pin].remote_vector == vector)
			vmm_ioapic_eoi_pin(ioapic, pin);
	}
}

void
vmm_ioapic_reset(struct vmm_ioapic *ioapic)
{
	int pin;

	ioapic->pending_eoi = 0;
	ioapic->id = 1U << 24;
	ioapic->ioregsel = 0;
	for (pin = 0; pin < VMM_IOAPIC_PINS; pin++) {
		ioapic->rtbl[pin].reg = IOART_INTMSET;
		ioapic->rtbl[pin].asserted = false;
	}
}
