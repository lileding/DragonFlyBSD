#!/bin/sh
# Verify an unprivileged x86_64 stage and its unpartitioned UFS1 image.
set -eu
export DESTDIR=$1/world/root
test -x "$DESTDIR/bin/sh"
test -s "$DESTDIR/etc/spwd.db"
test -s "$DESTDIR/etc/pwd.db"
test ! -u "$DESTDIR/usr/bin/passwd"
grep -q '^MACHINE_ARCH=x86_64$' "$DESTDIR/etc/os-release"
grep -Eq '^/dev/vkd0[[:space:]]+/[[:space:]]+ufs' "$DESTDIR/etc/fstab"
sh tools/bootstrap/tests/test-initrd.sh
test "$(wc -c <"$1/world.img")" -eq 2147483648
test "$(od -An -tx4 -j 9564 -N 4 "$1/world.img" | tr -d ' ')" = 00011954
# root:wheel, mode 04555 and SF_IMMUTABLE in the Darwin staging attribute.
[ "$(uname -s)" = Darwin ] || exit 0
for prog in passwd chpass; do
	meta=$(xattr -px org.dragonflybsd.install.v1 "$DESTDIR/usr/bin/$prog")
	test "$(echo "$meta" | tr -d '[:space:]')" = 00000000000000006D09000000000200
done
