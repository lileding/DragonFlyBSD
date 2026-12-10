#!/bin/sh
# Verify an unprivileged stage and its unpartitioned UFS1 image.
set -eu
arch=${2:-x86_64}
export DESTDIR=$1/world/root
test -x "$DESTDIR/bin/sh"
test -s "$DESTDIR/etc/spwd.db"
test -s "$DESTDIR/etc/pwd.db"
test ! -u "$DESTDIR/usr/bin/passwd"
grep -qx "MACHINE_ARCH=$arch" "$DESTDIR/etc/os-release"
case $arch in
aarch64) machine=b700 ;;
riscv64) machine=f300 ;;
x86_64) machine= ;;
*) echo "Unknown ELF architecture: $arch" >&2; exit 1 ;;
esac
if [ -n "$machine" ]; then
	for file in ttys disktab; do
		cmp "etc/etc.$arch/$file" "$DESTDIR/etc/$file"
		cmp "$DESTDIR/etc/$file" "$DESTDIR/usr/share/examples/etc/$file"
	done
	for file in bin/sh bin/ps sbin/init usr/bin/cc usr/sbin/sshd \
	    libexec/ld-elf.so.2 lib/libc.so.8 lib/libm.so.4 rescue/rescue; do
		# Check ELF class, endianness and e_machine in the installed image.
		elf=$DESTDIR/$file
		test "$(od -An -tx1 -N6 "$elf" | tr -d ' ')" = 7f454c460201
		test "$(od -An -tx1 -j18 -N2 "$elf" | tr -d ' ')" = "$machine"
	done
	test ! -e "$DESTDIR/boot/kernel/kernel"
else
	grep -Eq '^/dev/vkd0[[:space:]]+/[[:space:]]+ufs' "$DESTDIR/etc/fstab"
fi
sh tools/bootstrap/tests/test-initrd.sh
test "$(wc -c <"$1/world.img")" -eq 2147483648
test "$(od -An -tx4 -j 9564 -N 4 "$1/world.img" | tr -d ' ')" = 00011954
# root:wheel, mode 04555 and SF_IMMUTABLE in the Darwin staging attribute.
[ "$(uname -s)" = Darwin ] || exit 0
for prog in passwd chpass; do
	meta=$(xattr -px org.dragonflybsd.install.v1 "$DESTDIR/usr/bin/$prog")
	test "$(echo "$meta" | tr -d '[:space:]')" = 00000000000000006D09000000000200
done
