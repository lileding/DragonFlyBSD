#!/bin/sh
# Exercise the ordinary install targets without any image-specific options.
set -eu
make=$1
root=$2
test ! -e "$root"
for dest in '' / /usr/.. relative; do
	if "$make" TARGET_ARCH=x86_64 DESTDIR="$dest" -n installworld >/dev/null 2>&1; then
		echo "Accepted unsafe DESTDIR '$dest'" >&2
		exit 1
	fi
done
mkdir "$root"
stage() {
	"$make" TARGET_ARCH=x86_64 -DNO_ALTCOMPILER DESTDIR="$root" "$@"
}
stage installworld
DESTDIR="$root" sh tools/bootstrap/tests/test-initrd.sh
stage distribution
test -x "$root/bin/sh"
test -s "$root/etc/spwd.db"
test ! -u "$root/usr/bin/passwd"
grep -qx 'MACHINE_ARCH=x86_64' "$root/etc/os-release"
stage KERNCONF=VKERNEL64 installkernel
obj=$(stage -v KRNLOBJDIR)
cmp "$obj/VKERNEL64/kernel.stripped" "$root/boot/kernel/kernel"
sh tools/bootstrap/tests/test-module-set.sh "$obj/VKERNEL64" \
    "$root/boot/kernel" "$(stage -v CTOOLSDEST)"
