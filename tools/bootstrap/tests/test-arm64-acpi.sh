#!/bin/sh
# Check the kernel's XSDT inventory and ACPI PCIe attachment in a QEMU virt serial log.
set -eu
awk -v disks="${2:-2}" '
# EFI text output may position the cursor before each character.
/\033/ { gsub(/\033\[[0-9;:]*[A-Za-z]/, "") }
/^EFI: SPCR PL011 base=0x9000000[[:space:]]*$/ { loader++ }
/\[arm64\] initarm: modulep\(VA\)=/ { early = (loader == 1) }
/^\[arm64\] ttbr1 switching/ { switching = early }
/^\[arm64\] ttbr1 switch done/ { switched = switching }
/^ACPI: RSDP at / { rsdp++ }
/^ACPI: XSDT at / { expected = $NF + 0 }
/^ACPI: table / { seen[$3]++; count++ }
/^PL011: SPCR base=0x9000000 irq=33[[:space:]]*$/ { port = (switched == 1 && seen["SPCR"]) }
/^GIC: MADT dist=0x8000000 cpu=0x8010000[[:space:]]*$/ { bases++ }
/^GIC: GTDT virtual timer IRQ 27[[:space:]]*$/ { timer++ }
/^GIC: initialized/ { initialized = (bases == 1 && timer == 1) }
/^acpi0: .* on motherboard/ { acpi++ }
/^pcib0: .*ECAM.* on acpi0/ { bridge = (acpi == 1) }
/^pcib0: ECAM PA 0x4010000000 .*bus 0\.\.255 domain 0/ { high = bridge }
/^pci0: .* on pcib0/ { pci = high }
/^xhci0: .* on pci1/ { xhci = pci }
/^SMP: [0-9]+ CPUs active/ { cpus = $2 }
/^nvme[01]: mapped [0-9]+ MSIX IRQs/ {
	if ($3 == (cpus ? cpus + 1 : 2)) nvme += pci
}
END {
	exit !(xhci && nvme == disks && port && initialized == 1 && rsdp == 1 &&
	    expected == count && count == 8 + seen["BGRT"] && seen["BGRT"] <= 1 &&
	    seen["FACP"] && seen["MCFG"] && seen["PPTT"] &&
	    seen["DBG2"] && seen["IORT"] &&
	    seen["APIC"] && seen["GTDT"] && seen["SPCR"])
}' "$1"
