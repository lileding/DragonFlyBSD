#!/bin/sh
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
host_cc=$("$make" -C lib/libncurses/gen -v HOST_CC)
"$make" -C lib/libncurses/gen -n make_keys.nx make_hash.nx >"$tmp/commands"
grep -F "$host_cc " "$tmp/commands" | grep -E -- '-o make_(keys|hash)\.nx ' >"$tmp/links"
test "$(wc -l <"$tmp/links")" -eq 2
if grep -E -- '-static|--version-script' "$tmp/links"; then exit 1; fi
"$make" -C lib/libncurses/libncurses -n expanded.c lib_gen.c >"$tmp/commands"
grep -E 'MKexpanded\.sh[[:space:]]+"cc" -E' "$tmp/commands"
grep -F 'MKlib_gen.sh "cc -E' "$tmp/commands"
