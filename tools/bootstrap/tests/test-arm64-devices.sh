#!/bin/sh
# Usage: test-arm64-devices.sh serial.log
# QEMU virt, NVMe root, AHCI and USB scratch disks, usb-kbd and usb-mouse.
# Run sysctl hw.physmem hw.availpages machdep.efi_systbl, dhclient em0,
# ifconfig em0, tty over SSH, and vmstat -iv after disk I/O. Print
# "daN verified" only on successful cmp for each disk. Reconnect the USB
# disk and print "replug-verified" after comparing its data again.
# Run kldstat with snp.ko loaded and kldunload snp && echo snp-unloaded.
set -eu
sh "$(dirname "$0")/test-arm64-uefi.sh" "$1"
awk '
{ sub(/\r+$/, "") }
/^hw\.physmem: / { bytes = $2 }
/^hw\.availpages: / { pages = $2 }
/^machdep\.efi_systbl: / { efi = $2 }
/^da[0-9]+ at ahci[0-9]+ / { sata = $1 }
/^da[0-9]+ at umass-sim[0-9]+ / { usb = $1; attached++ }
/^umass[0-9]+: detached/ { detached = attached }
/^ums[0-9]+: .* on usbus/ { mouse = 1 }
/^ukbd[0-9]+: .* on usbus/ { keyboard = 1 }
/^da[0-9]+ verified$/ { verified[$1] = 1 }
/^replug-verified$/ { replug = detached && attached > detached }
/^irq36 +0: xhci0 / && $4 > 0 { xhci = 1 }
/^irq[0-9]+ +[0-9]+: ahci0 / && $4 > 0 { ahci = 1 }
/^starting dhclient on em0/ { client = 1 }
/^[ \t]*inet 10\.0\.2\.[0-9]+ / { dhcp = client }
/^\/dev\/pts\/[0-9]+$/ { pty = 1 }
/^[ ]*[0-9]+ .* snp\.ko$/ { module = 1 }
/^snp-unloaded$/ { unloaded = module }
/panic:|First FIS failed/ { failed = 1 }
END {
	exit !(!failed && bytes > 0 && bytes == pages * 4096 && efi > 0 &&
	    sata != usb && verified[sata] && verified[usb] && replug &&
	    ahci && xhci && mouse && keyboard && dhcp && pty && unloaded)
}
' "$1"
