#!/bin/sh
# Check the headers used by host tools and the flags seen by world submakes.
set -eu
make=$1
tools=$2
host=$(uname -s | tr '[:upper:]' '[:lower:]')
config=$PWD/tools/bootstrap/toolchain
gnu=$tools$PWD/gnu/usr.bin
gcc=gnu/usr.bin/cc120
backend=backends/guts/guts-common
bu=$gnu/binutils234

grep -Fq "$config/$host/config.h" "$gnu/cc120/$backend/.depend"
grep -Fq "$config/libbfd/config.h" "$bu/block1/libbfd/.depend"
case $host in
darwin)
	file -L "$tools/usr/libexec/gcc120/liblto_plugin.so" | grep -q 'Mach-O.*bundle'
	grep -Fq "$config/darwin/gas/config.h" "$bu/block2/gas/.depend"
	grep -Fq "$config/darwin/libbacktrace/config.h" \
	    "$gnu/cc120/support-libs/libbacktrace/.depend" ;;
linux)
	grep -Fq "$config/linux/config.h" "$bu/block1/libiberty/.depend"
	grep -Fq "$config/linux/ctf/config.h" "$bu/block1/libctf/.depend" ;;
esac

# GCC generators run on the host even when building the target compiler.
world() {
	WORLDBUILD=1 "$make" -C "$1" -f /dev/null MACHINE_ARCH=x86_64 -v "$2"
}
for flag in CROSS_CFLAGS MKDEP; do
	world "$gcc/cc_tools/libcpp" "$flag" | grep -Fq -- "-I$config/$host"
done
if [ "$host" = linux ]; then
	world lib/libmagic/mkmagic CROSS_CFLAGS | grep -Fq 'compat/linux/mkmagic'
	world lib/libmagic/mkmagic LDADD | grep -Fq -- -lbsd
fi
for flag in CFLAGS CROSS_CFLAGS MKDEP; do
	flags=$(world "$gcc/$backend" "$flag")
	case "$flags" in
	*"$config"*) echo "Host config leaked into target GCC" >&2; exit 1 ;;
	esac
done

stages=$("$make" TARGET_ARCH=x86_64 -v WMAKE -v BMAKE)
if printf '%s\n' "$stages" | grep -Eq "DFLY_CTOOLS|bootstrap/toolchain"; then
	echo "Cross tool configuration leaked to another stage" >&2
	exit 1
fi
