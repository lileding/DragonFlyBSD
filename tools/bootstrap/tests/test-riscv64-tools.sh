#!/bin/sh
set -eu
tools=$1
bin=$tools/usr/bin
export OBJFORMAT_PATH=$tools PATH="$bin:$PATH" CCVER=gcc120 LDVER=ld.bfd BINUTILSVER=binutils234
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
env -u LDVER "$bin/ld" --version | grep -q "GNU ld"
sh tools/bootstrap/tests/test-riscv64.sh "$bin" "$tmp/asm"
sh tools/bootstrap/tests/test-riscv64-gcc.sh "$tools" "$tmp/cc"
# Exception call-site tables must assemble with the in-tree RISC-V GAS.
echo 'void f(); int g() { try { f(); } catch (...) { return 1; } return 0; }' |
    "$bin/c++" -fexceptions -x c++ -c -o "$tmp/exception.o" -
echo 'extern "C" void _start() { for (;;) {} }' |
    "$bin/c++" -flto -ffreestanding -nostdlib -static -x c++ -o "$tmp/cxx" -
"$bin/readelf" -h "$tmp/cxx" | grep -Eq 'Machine: +RISC-V'
