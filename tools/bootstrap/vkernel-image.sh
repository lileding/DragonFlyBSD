#!/bin/sh
# From the source root after buildworld, with the same MAKEOBJDIRPREFIX.
# Usage: sh tools/bootstrap/vkernel-image.sh /absolute/path/to/bmake output-dir
# For an isolated vkernel console only. The default root password is empty.
set -eu
: "${MAKEOBJDIRPREFIX:?}"
test "$(uname -s)" = Darwin
make=$1
out=$(cd "$2" && pwd)
test ! -e "$out/world.ufs"
export DESTDIR="$out/root" DFLY_INSTALL_META=1
mkdir -m 755 "$DESTDIR"
set -- -f Makefile.inc1 -DNO_ALTCOMPILER TARGET_ARCH=x86_64
tools=$("$make" "$@" -V '${BTOOLSDEST}')
STRIPBIN=$("$make" "$@" -V '${CTOOLSDEST}/usr/libexec/${WORLD_BINUTILSVER}/elf/strip')
export STRIPBIN
test -x "$STRIPBIN"
set -- "$@" -DNO_BACKUP -DNOFSCHG MTREE_FSCHG=-W ZIC_UG_FLAGS= \
    INSTALL="$tools/usr/bin/install -U -N $PWD/etc"
"$make" "$@" installworld
sh tools/bootstrap/test-initrd.sh
"$make" "$@" -f - host-distribution <<'MAKE'
host-distribution:
	cd ${.CURDIR}/etc; ${IMAKEENV} make distribution
MAKE
cd "$DESTDIR/etc"
printf '/dev/vkd0\t/\tufs\trw\t1 1\nproc\t/proc\tprocfs\trw\t0 0\n' >fstab
printf '%s\n' 'hostname="crossworld.localdomain"' 'sshd_enable="NO"' \
    'sendmail_enable="NONE"' 'dumpdev="NO"' 'blanktime="NO"' >rc.conf
awk '/^console[[:space:]]/ {print "console\t\"/usr/libexec/getty Pc\"\tcons25\ton secure"; next}
    !/^#/ {sub(/[[:space:]]on[[:space:]]/, " off ")} {print}' ttys >ttys.new
mv ttys.new ttys
cd - >/dev/null
umask 077
awk -f tools/bootstrap/world-spec.awk >"$out/world.spec"
"$tools/usr/sbin/makefs" -N "$PWD/etc" -F "$out/world.spec" \
    -t ffs -o version=1 -s 2g "$out/world.ufs" "$DESTDIR"
