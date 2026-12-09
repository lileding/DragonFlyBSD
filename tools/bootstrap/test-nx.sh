#!/bin/sh
# Inspect the commands for both sides of a Darwin world build.
set -eu
make=$1
: "${HOST_CC:?set HOST_CC}" "${HOST_CXX:?set HOST_CXX}"
export WORLDBUILD=1 MACHINE_ARCH=x86_64 MACHINE=x86_64 MACHINE_PLATFORM=pc64
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
MAKEOBJDIRPREFIX="$tmp" "$make" -C lib/libncurses/libncurses -n \
    LDFLAGS=-Wl,--version-script=Version.map make_keys make_hash expanded.c lib_gen.c >"$tmp/ncurses"
for tool in make_keys make_hash; do
	grep -F -- "-o $tool" "$tmp/ncurses" >"$tmp/link"
	if grep -E -- "-static|--version-script" "$tmp/link"; then exit 1; fi
done
for script in MKexpanded.sh MKlib_gen.sh; do
	grep -F "$script " "$tmp/ncurses" | grep -F "$HOST_CC"
done
for lib in libtic libncurses; do
	"$make" -C "lib/libncurses/$lib" -v CFLAGS -v MKDEP >"$tmp/$lib"
done
test "$(grep -c compat/darwin.h "$tmp/libtic")" = 2
if grep -q compat/darwin.h "$tmp/libncurses"; then exit 1; fi
cd "$tmp"
printf 'int main(void) { return 0; }\n' >main.c
printf 'int helper() { return 1; }\n' >helper.cc
printf 'PROGS_CXX=probe\nSRCS_probe=main.c helper.cc\n.include <bsd.hostprog.mk>\n' >Makefile
"$make" -DNOMAN -n depend all >host
grep -F "CC=$HOST_CC " host || { cat host; exit 1; }
grep -F "CC=$HOST_CXX " host
grep -F "$HOST_CC " host | grep 'main.c' | grep -v 'CC='
grep -F "$HOST_CXX " host | grep 'helper.cc' | grep -v 'CC='
grep -F "$HOST_CXX " host | grep 'probe.nx'
# A versioned GCC path also identifies the matching C++ driver.
(unset HOST_CXX; "$make" -v NXCXX) >inferred
grep -F "$HOST_CXX" inferred
printf 'PROG_CXX=probe\nSRCS=main.c helper.cc\n.include <bsd.prog.mk>\n' >Makefile
"$make" -DNOMAN -n depend all >target
grep -F 'CC=cc ' target
grep -F 'CC=c++ ' target
if grep -F -e "$HOST_CC" -e "$HOST_CXX" target; then
	echo "Host compiler leaked into target build" >&2
	exit 1
fi
