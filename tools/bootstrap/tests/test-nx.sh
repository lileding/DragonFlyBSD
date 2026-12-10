#!/bin/sh
# Use the real stage compilers for both preprocessing and compilation.
set -eu
make=$1
root=$(pwd -P)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
stage() {
	"$make" TARGET_ARCH=x86_64 -DNO_ALTCOMPILER -v "$1"
}
tools=$(stage CTOOLSDEST)
path=$(stage STRICTTMPPATH)
export WORLDBUILD=1 MACHINE_ARCH=x86_64 MACHINE=x86_64 MACHINE_PLATFORM=pc64
export OBJFORMAT_PATH="$tools" CCVER=gcc120 LDVER=ld.bfd BINUTILSVER=binutils234
cd "$tmp"
for lang in c cc; do
	touch "host.$lang.h" "target.$lang.h"
	cat >"test.$lang" <<EOF
#if defined(__APPLE__) || defined(__linux__)
#include "host.$lang.h"
#elif defined(__DragonFly__)
#include "target.$lang.h"
#else
#error Unexpected compiler
#endif
EOF
done
echo 'int main(void) { return 0; }' >>test.c
mv test.cc helper.cc
printf 'PROGS_CXX=probe\nSRCS_probe=test.c helper.cc\n.include <bsd.hostprog.mk>\n' >Makefile
PATH="$path" "$make" -DNOMAN -DNOEXTRADEPEND depend all
./probe.nx
grep -q host.c.h .depend
grep -q host.cc.h .depend
mv .depend host.dep
sed 's/bsd.hostprog/bsd.prog/;s/PROGS_CXX/PROG_CXX/;s/SRCS_probe/SRCS/' Makefile >target.mk
mv target.mk Makefile
PATH="$path" "$make" -DNOMAN -DNOEXTRADEPEND depend test.o helper.o
grep -q target.c.h .depend
grep -q target.cc.h .depend
"$tools/usr/bin/readelf" -h test.o helper.o >headers
test "$(grep -c 'Advanced Micro Devices X86-64' headers)" = 2
cd "$root"
"$make" -C lib/libncurses/libncurses -n LDFLAGS=-Wl,--version-script=Version.map \
    make_keys make_hash expanded.c lib_gen.c >"$tmp/commands"
grep -E -- '-o make_(keys|hash)' "$tmp/commands" >"$tmp/links"
if grep -E -- '-static|--version-script' "$tmp/links"; then exit 1; fi
host_cc=$("$make" -C lib/libncurses/libncurses -v HOST_CC)
grep -F "MKexpanded.sh \"$host_cc\"" "$tmp/commands"
grep -F "MKlib_gen.sh \"$host_cc -E" "$tmp/commands"
