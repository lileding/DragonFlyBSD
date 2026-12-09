#!/bin/sh
set -eu
make=$1
check() {
	case " $1 " in
	*" $2 "*) test "$3" = yes ;;
	*) test "$3" = no ;;
	esac
}
for arch in aarch64 x86_64; do
	case $arch in
	aarch64) enabled=no ;;
	x86_64) enabled=yes ;;
	esac
	world=$("$make" -f Makefile.inc1 TARGET_ARCH="$arch" -v SUBDIR)
	gnu=$("$make" -C gnu/usr.bin MACHINE_ARCH="$arch" -v SUBDIR)
	for goal in all install; do
		libs=$("$make" -C lib MACHINE_ARCH="$arch" -v SUBDIR "$goal")
		check "$libs" libnvmm "$enabled"
		check "$libs" libvgl "$enabled"
		check "$libs" libkvm yes
	done
	check "$world" stand "$enabled"
	check "$gnu" gdb "$enabled"
	check "$world" bin yes
	check "$gnu" cc120 yes
done
check "$("$make" -C gnu/usr.bin MACHINE_ARCH=x86_64 -DNO_GDB -v SUBDIR)" gdb no

# Substitute a harmless child command so a broken cd cannot recurse.
for target in all missing-child; do
	if "$make" -C bin SUBDIR=missing-child MAKE='echo child-invoked' \
	    "$target" >/dev/null 2>&1; then
		echo "missing subdirectory accepted by $target" >&2
		exit 1
	fi
done
