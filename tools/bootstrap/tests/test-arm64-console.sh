#!/bin/sh
# Boot uefi.img with ramfb and usb-kbd on xHCI. Log in on both consoles.
# On the keyboard run "tty > /tmp/kbd-tty" and "id -u > /tmp/kbd-uid".
# On serial run id -u, mount, sysctl hw.model and cat both files, then vmstat -iv.
set -eu
sh "$(dirname "$0")/test-arm64-uefi.sh" "$1"
awk '
/\033/ { gsub(/\033\[[0-9;:]*[A-Za-z]/, "") }
{ sub(/\r+$/, "") }
/EFI framebuffer information:/ { gop = 1 }
/^ACPI: table BGRT / { bgrt = 1 }
/^irq[0-9]+ .*swi.*taskq/ && $(NF - 1) > 0 { swi = 1 }
/^sc0: EFI_FB / { screen = gop }
/^ukbd[0-9]+: .* on usbus[0-9]+/ { keyboard = 1 }
/^hw\.model: ARM 64-bit$/ { model = 1 }
/^\/dev\/ttyv0$/ { localtty = 1; next }
localtty { root = ($0 == "0"); localtty = 0 }
END { exit !(bgrt && swi && screen && keyboard && model && root) }
' "$1"
