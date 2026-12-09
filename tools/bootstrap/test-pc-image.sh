#!/bin/sh
# Check the BIOS signature, active DragonFly slice, disklabel and UFS1.
set -eu
disk=$1
read_at() {
	od -An -j "$1" -N "$2" -tx"$2" "$disk" | tr -d ' '
}
test "$(read_at 510 2)" = aa55
test "$(read_at 446 1)" = 80
test "$(read_at 450 1)" = 6c
test "$(read_at 454 4)" = 00000800
test "$(read_at 1049088 4)" = 82564557
test "$(read_at 1049220 4)" = 82564557
test "$(read_at 1049240 4)" = 00000800
test "$(read_at 1058140 4)" = 00011954
