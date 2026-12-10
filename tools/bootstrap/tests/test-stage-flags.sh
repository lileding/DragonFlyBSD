#!/bin/sh
# Check the flags seen by real subdirectories after their makefiles load.
set -eu
make=$1
host_cc=$("$make" TARGET_ARCH=x86_64 -v HOST_CC)
host_cxx=$("$make" TARGET_ARCH=x86_64 -v HOST_CXX)
compat=$PWD/tools/bootstrap/compat

# Both the compiler and mkdep need the same forced includes.
bootstrap() {
	DFLY_BTOOLS=1 "$make" -C bin/dd -v "$1"
}
test "$(bootstrap CC)" = "$host_cc"
for var in CFLAGS MKDEP; do
	bootstrap "$var" | grep -Fq -- "-include $compat/btools.h"
done

export WORLDBUILD=1 MACHINE_ARCH=x86_64 MACHINE=x86_64 MACHINE_PLATFORM=pc64
generator() {
	"$make" -C share/syscons/mapsmk -v "$1"
}
test "$(generator CC)" = "$host_cc"
test "$(generator CXX)" = "$host_cxx"
for var in NXCFLAGS MKDEP; do
	generator "$var" | grep -Fq -- "-I$compat/mapsmk"
done

# A normal target must not inherit the host generator's flags.
test "$("$make" -C bin/cat -v CC)" = cc
test "$("$make" -C bin/cat -v CXX)" = c++
flags=$("$make" -C bin/cat -v CFLAGS -v CROSS_CFLAGS -v MKDEP -v LDADD)
case "$flags" in
*"$compat"*|*-lbsd*|*libdfcompat*) echo "Host flags leaked into bin/cat" >&2; exit 1 ;;
esac
