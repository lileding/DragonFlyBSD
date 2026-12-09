#!/bin/sh
# Check the target binaries produced by a static world build.
set -eu
tools=$1
obj=$2
export PATH="$tools/usr/bin:$PATH" OBJFORMAT_PATH="$tools" BINUTILSVER=binutils234
for prog in xz xzdec lzmainfo tar cpio bsdcat unzip file zstd; do
	case $prog in tar|cpio|unzip) name=bsd$prog ;; *) name=$prog ;; esac
	elf=$obj/usr.bin/$prog/$name
	test -x "$elf" || { echo "Missing $prog" >&2; exit 1; }
	readelf -h "$elf" | grep -Eq 'Machine: +AArch64'
	readelf -n "$elf" | grep -q DragonFly
	headers=$(readelf -l "$elf")
	case $headers in *INTERP*) echo "Dynamic $prog" >&2; exit 1 ;; esac
done
