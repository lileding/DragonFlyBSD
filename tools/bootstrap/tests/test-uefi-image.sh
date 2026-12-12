#!/bin/sh
# Check both GPTs, the ESP, disklabel64 copies and the UFS1 root.
set -eu
out=$2
disk=$out/uefi.img
read_at() {
	od -An -j "$1" -N "$2" -tx"$2" "$disk" | tr -d ' '
}
test -s "$disk"
test "$(read_at 510 2)" = aa55
test "$(read_at 450 1)" = ee
last=$(($(wc -c <"$disk") - 512))
for header in 512 "$last"; do
	test "$(read_at "$header" 8)" = 5452415020494645
	table=$((0x$(read_at $((header + 72)) 8) * 512))
	test "$(read_at "$table" 4)" = c12a7328
	test "$(read_at $((table + 128)) 4)" = 3d48ce54
	esp=$((0x$(read_at $((table + 32)) 8) * 512))
	slice=$((0x$(read_at $((table + 160)) 8) * 512))
	test "$(read_at $((esp + 82)) 4)" = 33544146
	test "$(read_at $((esp + 510)) 2)" = aa55
	test "$(read_at $((slice + 512)) 4)" = c4464c59
done
backup=$((slice + 0x$(read_at $((slice + 576)) 8)))
test "$(read_at $((backup + 512)) 4)" = c4464c59
test "$(read_at $((backup + 516)) 4)" = "$(read_at $((slice + 516)) 4)"
root=$((slice + 0x$(read_at $((slice + 712)) 8)))
test "$(read_at $((root + 9564)) 4)" = 00011954
test ! -e "$out/uefi/root/boot.config"
arch=${4:-x86_64}
case "$arch" in
aarch64) dev=nvme0s1a; boot=BOOTAA64.EFI; conf=ARM64_GENERIC ;;
x86_64) dev=ad0s1a; boot=BOOTX64.EFI; conf=X86_64_GENERIC ;;
*) echo "Unknown EFI architecture: $arch" >&2; exit 1 ;;
esac
grep -Fxq "vfs.root.mountfrom=\"ufs:$dev\"" "$out/uefi/root/boot/loader.conf"
grep -Eq "^/dev/$dev[[:space:]]+/[[:space:]]+ufs" "$out/uefi/root/etc/fstab"
cmp "$out/uefi/root/boot/boot1.efi" "$out/uefi/esp/EFI/BOOT/$boot"
test -s "$out/uefi/root/boot/loader.efi"
export DESTDIR="$out/uefi/root"
sh tools/bootstrap/tests/test-initrd.sh
obj=${3:-$("$1" TARGET_ARCH="$arch" -v KRNLOBJDIR)}
kernel=$obj/$conf
cmp "$kernel/kernel.stripped" "$DESTDIR/boot/kernel/kernel"
[ "$arch" = x86_64 ] || exit 0
tools=$("$1" TARGET_ARCH=x86_64 -v CTOOLSDEST)
sh tools/bootstrap/tests/test-module-set.sh "$kernel" "$DESTDIR/boot/kernel" "$tools"
