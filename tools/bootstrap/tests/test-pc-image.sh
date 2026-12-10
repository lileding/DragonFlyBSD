#!/bin/sh
# Check the BIOS signature, active DragonFly slice, disklabel and UFS1.
set -eu
make=$1
out=$2
disk=$out/bios.img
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
sectors=0x$(read_at 458 4)
test "$(wc -c <"$disk")" -eq $((1048576 + 512 * sectors))
obj=${3:-$("$make" TARGET_ARCH=x86_64 -v KRNLOBJDIR)}
tools=$("$make" TARGET_ARCH=x86_64 -v CTOOLSDEST)
kernel=$obj/X86_64_GENERIC
export DESTDIR="$out/bios/root"
boot=$DESTDIR/boot/kernel
grep -qx 'MACHINE_PLATFORM=pc64' "$kernel/Makefile"
cmp "$kernel/kernel.stripped" "$boot/kernel"
grep -Eq '^/dev/ad0s1a[[:space:]]+/[[:space:]]+ufs' "$DESTDIR/etc/fstab"
sh tools/bootstrap/tests/test-initrd.sh
for name in nata virtio_blk i915 udf libiconv; do
	test -s "$boot/$name.ko"
done
sh tools/bootstrap/tests/test-module-set.sh "$kernel" "$boot" "$tools"
