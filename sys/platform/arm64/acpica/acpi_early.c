/*-
 * Copyright (c) 2001 Mitsuru IWASAKI
 * Copyright (c) 2015 The FreeBSD Foundation
 * All rights reserved.
 *
 * This software was developed by Andrew Turner under
 * sponsorship from the FreeBSD Foundation.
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
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/efi.h>

#include <machine/gic.h>
#include <machine/md_var.h>
#include <machine/metadata.h>
#include <machine/vmparam.h>

#include <contrib/dev/acpica/source/include/acpi.h>

#define SPCR_INTERRUPT_GIC	(1U << 3)

/* Table traversal adapted from FreeBSD sys/arm64/acpica/acpi_machdep.c. */
static const void *
map_acpi_memory(const struct efi_map_header *map, vm_paddr_t address,
    size_t length)
{
	const struct efi_md *descriptor;
	const char *entries;
	uint64_t offset, first, last;

	if (!PHYS_IN_DMAP(address) || length == 0 ||
	    length > dmap_phys_max - address ||
	    map->descriptor_size < sizeof(*descriptor))
		return (NULL);

	entries = (const char *)map + roundup2(sizeof(*map), 16);
	for (offset = 0; offset < map->memory_size &&
	    map->descriptor_size <= map->memory_size - offset;
	    offset += map->descriptor_size) {
		descriptor = (const void *)(entries + offset);
		if (descriptor->md_type != EFI_MD_TYPE_RECLAIM &&
		    descriptor->md_type != EFI_MD_TYPE_FIRMWARE)
			continue;
		if (address < descriptor->md_phys)
			continue;
		first = address - descriptor->md_phys;
		last = first + (length - 1);
		if ((last >> EFI_PAGE_SHIFT) < descriptor->md_pages)
			return ((const void *)PHYS_TO_DMAP(address));
	}
	return (NULL);
}

static uint8_t
acpi_checksum(const void *table, size_t length)
{
	const uint8_t *bytes = table;
	uint8_t sum = 0;

	while (length-- != 0)
		sum += *bytes++;
	return (sum);
}

static const ACPI_TABLE_HEADER *
map_table(const struct efi_map_header *map, vm_paddr_t address)
{
	const ACPI_TABLE_HEADER *header;

	header = map_acpi_memory(map, address, sizeof(*header));
	if (header == NULL || header->Length < sizeof(*header))
		return (NULL);
	header = map_acpi_memory(map, address, header->Length);
	if (header == NULL || acpi_checksum(header, header->Length) != 0)
		return (NULL);
	return (header);
}

static ACPI_PHYSICAL_ADDRESS rsdp_phys;

ACPI_PHYSICAL_ADDRESS
AcpiOsGetRootPointer(void)
{
	return (rsdp_phys);
}

const struct acpi_table_madt *
arm64_acpi_scan_tables(const struct efi_map_header *map, int *timer_irq,
    vm_paddr_t *serial_base, int *serial_irq, enum psci_conduit *psci)
{
	const ACPI_TABLE_MADT *madt = NULL;
	const ACPI_TABLE_GTDT *gtdt;
	const ACPI_TABLE_SPCR *spcr;
	const ACPI_TABLE_RSDP *rsdp;
	const ACPI_TABLE_XSDT *xsdt;
	const ACPI_TABLE_HEADER *header;
	unsigned long address;
	unsigned int i, count, payload;

	*timer_irq = -1;
	*serial_base = 0;
	*serial_irq = -1;
	*psci = PSCI_NONE;
	if (!kgetenv_ulong("hint.acpi.0.rsdp", &address)) {
		kprintf("ACPI: no RSDP from EFI loader\n");
		return (NULL);
	}
	rsdp = map_acpi_memory(map, address, sizeof(*rsdp));
	if (rsdp == NULL || memcmp(rsdp->Signature, ACPI_SIG_RSDP, 8) != 0 ||
	    rsdp->Revision < 2 || rsdp->Length < sizeof(*rsdp) ||
	    map_acpi_memory(map, address, rsdp->Length) == NULL ||
	    acpi_checksum(rsdp, ACPI_RSDP_CHECKSUM_LENGTH) != 0 ||
	    acpi_checksum(rsdp, rsdp->Length) != 0) {
		kprintf("ACPI: invalid RSDP at %#lx\n", address);
		return (NULL);
	}
	kprintf("ACPI: RSDP at %#lx revision %u\n", address, rsdp->Revision);

	rsdp_phys = address;
	address = rsdp->XsdtPhysicalAddress;
	header = map_table(map, address);
	if (header == NULL ||
	    memcmp(header->Signature, ACPI_SIG_XSDT, ACPI_NAMESEG_SIZE) != 0) {
		kprintf("ACPI: invalid XSDT at %#lx\n", address);
		return (NULL);
	}
	xsdt = (const ACPI_TABLE_XSDT *)header;
	payload = header->Length - sizeof(*header);
	if (payload % sizeof(UINT64) != 0) {
		kprintf("ACPI: invalid XSDT length %u\n", header->Length);
		return (NULL);
	}
	count = payload / sizeof(UINT64);
	kprintf("ACPI: XSDT at %#lx entries %u\n", address, count);
	for (i = 0; i < count; ++i) {
		address = xsdt->TableOffsetEntry[i];
		header = map_table(map, address);
		if (header == NULL) {
			kprintf("ACPI: invalid table at %#lx\n", address);
			continue;
		}
		if (memcmp(header->Signature, ACPI_SIG_FADT, 4) == 0 &&
		    header->Length >= offsetof(ACPI_TABLE_FADT, ArmBootFlags) +
		    sizeof(UINT16)) {
			const ACPI_TABLE_FADT *fadt = (const void *)header;

			if (fadt->ArmBootFlags & ACPI_FADT_PSCI_COMPLIANT) {
				*psci = (fadt->ArmBootFlags & ACPI_FADT_PSCI_USE_HVC) ?
				    PSCI_HVC : PSCI_SMC;
				kprintf("PSCI: FADT ArmBootFlags=%#x, using %s\n",
				    fadt->ArmBootFlags, *psci == PSCI_HVC ? "HVC" : "SMC");
			}
		}
		if (memcmp(header->Signature, ACPI_SIG_MADT, ACPI_NAMESEG_SIZE) == 0)
			madt = (const ACPI_TABLE_MADT *)header;
		if (memcmp(header->Signature, ACPI_SIG_GTDT, ACPI_NAMESEG_SIZE) == 0) {
			gtdt = (const ACPI_TABLE_GTDT *)header;
			if (header->Length < offsetof(ACPI_TABLE_GTDT,
			    VirtualTimerInterrupt) + sizeof(gtdt->VirtualTimerInterrupt))
				panic("ACPI: truncated GTDT virtual timer interrupt");
			if (gtdt->VirtualTimerInterrupt < GIC_FIRST_PPI ||
			    gtdt->VirtualTimerInterrupt >= GIC_FIRST_SPI)
				panic("ACPI: invalid GTDT virtual timer PPI %u",
				    gtdt->VirtualTimerInterrupt);
			*timer_irq = gtdt->VirtualTimerInterrupt;
		}
		if (memcmp(header->Signature, ACPI_SIG_SPCR, ACPI_NAMESEG_SIZE) == 0) {
			spcr = (const ACPI_TABLE_SPCR *)header;
			if (header->Length < offsetof(ACPI_TABLE_SPCR, Interrupt) +
			    sizeof(spcr->Interrupt))
				panic("ACPI: truncated SPCR serial port");
			if (spcr->InterfaceType != ACPI_DBG2_ARM_PL011 ||
			    spcr->SerialPort.SpaceId != ACPI_ADR_SPACE_SYSTEM_MEMORY ||
			    spcr->SerialPort.BitOffset != 0)
				panic("ACPI: SPCR does not describe a PL011 MMIO port");
			if ((spcr->InterruptType & SPCR_INTERRUPT_GIC) == 0)
				panic("ACPI: SPCR has no GIC interrupt");
			if (spcr->Interrupt < GIC_FIRST_SPI ||
			    spcr->Interrupt >= GIC_MAX_IRQS)
				panic("ACPI: invalid SPCR SPI %u", spcr->Interrupt);
			*serial_base = spcr->SerialPort.Address;
			*serial_irq = spcr->Interrupt;
		}
		kprintf("ACPI: table %.4s at %#lx length %u\n",
		    header->Signature, address, header->Length);
	}
	return (madt);
}
