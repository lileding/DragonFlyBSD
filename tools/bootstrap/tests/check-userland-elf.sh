#!/bin/sh
# Check the ELF architecture and link mode of representative world artifacts.
set -eu
tools=$1
obj=$2
machine=$3
tmp=$4
export OBJFORMAT_PATH="$tools" BINUTILSVER=binutils234
readelf=$tools/usr/bin/readelf
for prog in bin/sh/sh bin/ps/ps sbin/init/init usr.bin/truss/truss usr.bin/zstd/zstd \
    sbin/devd/devd gnu/usr.bin/grep/grep/grep initrd/rescue/rescue; do
	test -x "$obj/$prog" || { echo "Missing $prog" >&2; exit 1; }
	"$readelf" -h "$obj/$prog" | grep -Eq "Machine: +$machine"
	"$readelf" -n "$obj/$prog" | grep -q DragonFly
done
"$readelf" -Wl "$obj/bin/sh/sh" | grep -Fq '/libexec/ld-elf.so.2'
"$readelf" -Wl "$obj/initrd/rescue/rescue" >"$tmp/headers"
if grep -q INTERP "$tmp/headers"; then
	echo "Rescue must be statically linked" >&2
	exit 1
fi
