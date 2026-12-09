#!/bin/sh
# Run after buildworld and buildkernel KERNCONF=X86_64_GENERIC.
# Usage: HOST_CC=gcc-12 sh tools/bootstrap/pc-image.sh /path/to/bmake output-dir
# Use only in an isolated QEMU guest. The console root password is empty.
set -eu
: "${MAKEOBJDIRPREFIX:?}" "${HOST_CC:?}"
test ! -e "$2/pc.img"
test ! -e "$2/pc-boot"
. tools/bootstrap/stage-world.sh
"$make" "$@" -DNO_MODULES_OLD KERNCONF=X86_64_GENERIC installkernel
test -s "$DESTDIR/boot/kernel/kernel"
printf '/dev/ad0s1a\t/\tufs\trw\t1 1\nproc\t/proc\tprocfs\trw\t0 0\n' >"$DESTDIR/etc/fstab"
printf '%s\n' '-h' >"$DESTDIR/boot.config"
printf '%s\n' 'boot_serial="YES"' 'console="comconsole"' 'autoboot_delay="2"' \
    'vfs.root.mountfrom="ufs:ad0s1a"' >"$DESTDIR/boot/loader.conf"
"$HOST_CC" -Wall -Wextra -Werror -fno-strict-aliasing \
    -o "$out/pc-boot" tools/bootstrap/pc-boot.c
umask 077
"$tools/usr/sbin/makefs" -N "$PWD/etc" -F "$out/world.spec" \
    -t ffs -o version=1 -s 2g "$out/world.ufs" "$DESTDIR"
"$out/pc-boot" "$DESTDIR/boot/mbr" "$DESTDIR/boot/boot" "$out/world.ufs" >"$out/pc.img"
dd if="$out/world.ufs" bs=8192 skip=1 >>"$out/pc.img"
sh tools/bootstrap/test-pc-image.sh "$out/pc.img"
