#!/bin/sh
# Check the staged world before packaging it for an isolated guest.
set -eu
root=$1
for file in etc/ttys etc/disktab; do
    test -s "$root/$file"
    test -s "$root/usr/share/examples/$file"
done
grep -q '^console[[:space:]]' "$root/etc/ttys"
grep -q '^minimum:' "$root/etc/disktab"
for exe in bin/sh bin/ps sbin/init usr/bin/cc usr/sbin/sshd libexec/ld-elf.so.2 \
    lib/libc.so.8 lib/libm.so.4 rescue/rescue; do
    case "$exe" in
        lib/*) test -r "$root/$exe" ;;
        *) test -x "$root/$exe" ;;
    esac
    test "$(od -An -tx1 -N 4 "$root/$exe" | tr -d ' ')" = 7f454c46
    test "$(od -An -tu2 -j 18 -N 2 "$root/$exe" | tr -d ' ')" = 183
done
test ! -e "$root/boot/kernel/kernel"
DESTDIR=$root sh tools/bootstrap/test-initrd.sh
