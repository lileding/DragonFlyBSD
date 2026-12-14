#!/bin/sh
# Check one QEMU virt boot of uefi.img through a multi-user root login.
# Run id -u and mount at the console before saving the serial log.
set -eu
sh "$(dirname "$0")/test-arm64-acpi.sh" "$1" 1
awk '
/\033/ { gsub(/\033\[[0-9;:]*[A-Za-z]/, "") }
{ sub(/\r+$/, "") }
/>> DragonFly EFI boot block/ { block = 1 }
/EFI: SPCR PL011 base=/ { loader = block }
/^efi0: UEFI Runtime Services initialized/ { runtime = loader }
/^Mounting root from ufs:nvme0s1a$/ { root = runtime }
/^UEFI RTC: / { clock = root }
/login: root/ { login = clock }
/^(.*# )?id -u$/ { checkuid = login; next }
checkuid { uid = ($0 == "0"); checkuid = 0 }
/^\/dev\/nvme0s1a on \/ \(ufs, local\)/ { mounted = login }
/^procfs on \/proc / { proc = login }
/^panic:|^nvme1:|^mountroot>/ { failed = 1 }
END { exit (failed || !mounted || !proc || !uid) }
' "$1"
