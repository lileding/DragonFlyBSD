#!/bin/sh
# Exercise the public compiler drivers after moving a newly installed toolchain.
set -eu
root=$(CDPATH= cd -P "$(dirname "$0")/../../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
sh "$root/build.sh" TARGET_ARCH=aarch64 DESTDIR="$work/install" installcrossworld
mv "$work/install" "$work/moved toolchain"
cd -P "$work"
work=$PWD
bin="$work/moved toolchain/bin"
test "$("$bin/cc" -dumpmachine)" = aarch64-pc-dragonflybsd
test "$("$bin/cc" -print-sysroot)" = "$work/moved toolchain/sysroot"
test "$("$bin/cc" -print-file-name=crt1.o)" = "$work/moved toolchain/sysroot/usr/lib/crt1.o"
test -x "$work/moved toolchain/sysroot/libexec/ld-elf.so.2"
"$bin/ld" --verbose >ld.script
grep -Fq 'SEARCH_DIR("=/usr/lib")' ld.script
cat > hello.c <<'C'
#include <stdio.h>
int main(void) { return puts("DragonFly") < 0; }
C
cat > hello.cc <<'CPP'
#include <iostream>
#include <stdexcept>
int main() {
    try { throw std::runtime_error("DragonFly"); }
    catch (const std::exception &e) { std::cout << e.what(); }
}
CPP
for compiler in cc c++; do
    case "$compiler" in cc) source=hello.c ;; c++) source=hello.cc ;; esac
    for mode in dynamic static; do
        set --
        if [ "$mode" = static ]; then set -- -static; fi
        "$bin/$compiler" "$@" "$source" -o hello
        "$bin/readelf" -h hello | grep -Eq 'Machine: +AArch64'
        "$bin/readelf" -l hello >segments
        if [ "$mode" = dynamic ]; then
            grep -Fq '/libexec/ld-elf.so.2' segments
        elif grep -q INTERP segments; then
            exit 1
        fi
    done
done
