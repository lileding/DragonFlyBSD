#!/bin/sh
# Boot QEMU virt with -smp N and run sysctl hw.ncpu, then run
# usched :MASK ps -o pid,lastcpu,comm for each single-bit mask in order.
# Usage: test-arm64-smp.sh serial.log [N]
set -eu
awk -v count="${2:-4}" '
{ sub(/\r+$/, "") }
/^SMP: MADT CPU[0-9]+ MPIDR=0x[0-9a-f]+$/ {
	if ($3 != "CPU" (seen + 0) || mpidr[$4]++)
		exit 1
	seen++
}
/^CPU Topology: cores_per_chip:/ { topology = ($4 + 0 == count) }
/^SMP: CPU[0-9]+ started$/ {
	if ($2 != "CPU" (started + 1))
		exit 1
	started++
}
/^SMP: [0-9]+ CPUs active/ { active = ($2 == count && $5 == sprintf("(mask=0x%x)", 2^count - 1)) }
/^hw\.ncpu: / { online = ($2 == count) }
online && /usched :[0-9]+ ps -o pid,lastcpu,comm/ {
	expect = index($0, "usched :" 2^bound " ps ") != 0
}
expect && $3 == "ps" {
	if ($2 != bound + 0)
		exit 1
	expect = 0
	bound++
}
/^Mounting root from ufs:nvme0s1a/ { root = 1 }
/panic:/ { exit 1 }
END {
	if (seen != count || started + 1 != count || !root ||
	    !topology || !active || !online || bound != count)
		exit 1
}
' "$1"
