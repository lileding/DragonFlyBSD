#!/bin/sh
# Usage: test-arm64-msix.sh serial.log (QEMU virt, NVMe first in the MSI pool)
# For each single-bit mask, run vmstat -iv before and after each command:
# usched :MASK dd if=/dev/nvme0s1a of=/dev/null bs=128k count=128
# usched :MASK dd if=/dev/zero oflag=sync of=/var/tmp/wMASK bs=64k count=128
set -eu
awk '
{ sub(/\r+$/, "") }
/^SMP: [0-9]+ CPUs active/ { cpus = $2 }
/^GICv2m: .* SPI / { base = $4 + 0 }
/^nvme0: mapped [0-9]+ MSIX IRQs/ { vectors = $3 }
/^irq36 +0: xhci0 / && $4 > 0 { xhci = 1 }
/usched :[0-9]+ dd / {
	for (cpu = 0; cpu < cpus; cpu++)
		if (index($0, "usched :" 2^cpu " dd "))
			break
	complete = 0
	op = /if=\/dev\/nvme0s1a / ? "read" : /oflag=sync/ ? "write" : ""
}
/^128\+0 records out$/ { complete = 1 }
/^irq[0-9]+ +[0-9]+: nvme0 / {
	vector = substr($1, 4) - base
	if (!cpus || vector < 0 || vector > cpus || $2 != (vector % cpus) ":") {
		print "Unexpected NVMe vector affinity:", $0
		exit 1
	}
	if (vector == 0 && $4 > 0)
		admin = 1
	if (op && complete && vector && vector % cpus == cpu &&
	    vector in prev && $4 > prev[vector])
		seen[cpu, op] = 1
	prev[vector] = $4
}
/^Total / { op = "" }
/panic:|Interrupt polling/ { exit 1 }
END {
	if (!xhci || !admin || !cpus || vectors != cpus + 1)
		exit 1
	for (i = 0; i < cpus; i++)
		if (!seen[i, "read"] || !seen[i, "write"])
			exit 1
}
' "$1"
