#!/bin/sh
# Run as root in the isolated OVMF guest, from the directory of these tests.
set -eu
test "$(sysctl -b machdep.efi_map | wc -c)" -gt 0
test "$(stat -f %u /etc/login.conf)" = 0
test "$(stat -f %u /etc/pam.d/login)" = 0
gpt -r show ad0
disklabel64 -r ad0s1
sh ./test-pc-guest.sh
