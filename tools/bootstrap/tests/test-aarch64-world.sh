#!/bin/sh
# Validate a built world without installing it or executing target binaries.
set -eu
tools=$1
world=$2
obj=$world$PWD
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for test in headers libgcc libc pipe setjmp libm atomic cxx evtr dynamic kvm truss ktrdump; do
	sh "tools/bootstrap/tests/test-aarch64-$test.sh" "$tools" "$world" "$tmp/$test"
done

export OBJFORMAT_PATH="$tools" BINUTILSVER=binutils234
readelf=$tools/usr/bin/readelf
for prog in bin/sh/sh bin/ps/ps sbin/init/init usr.bin/truss/truss usr.bin/zstd/zstd \
    sbin/devd/devd gnu/usr.bin/grep/grep/grep initrd/rescue/rescue; do
	test -x "$obj/$prog" || { echo "Missing $prog" >&2; exit 1; }
	"$readelf" -h "$obj/$prog" | grep -Eq 'Machine: +AArch64'
	"$readelf" -n "$obj/$prog" | grep -q DragonFly
done
"$readelf" -Wl "$obj/bin/sh/sh" | grep -Fq '/libexec/ld-elf.so.2'
"$readelf" -Wl "$obj/initrd/rescue/rescue" >"$tmp/headers"
if grep -q INTERP "$tmp/headers"; then
	echo "Rescue must be statically linked" >&2
	exit 1
fi
