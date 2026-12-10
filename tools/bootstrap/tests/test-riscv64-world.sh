#!/bin/sh
set -eu
tools=$1
world=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
sh tools/bootstrap/tests/test-riscv64-headers.sh "$tools" "$world"
sh tools/bootstrap/tests/test-riscv64-userland.sh "$tools" "$tmp/probe"
sh tools/bootstrap/tests/test-riscv64-dlopen.sh "$tools" "$tmp"
for test in binary128-libm atomic; do
	sh "tools/bootstrap/tests/test-$test.sh" "$tools" "$world" "$tmp/$test"
done
scripts=$world$PWD/gnu/usr.bin/binutils234/block2/ld/ldscripts
grep -Fqx 'OUTPUT_ARCH(riscv:rv64)' "$scripts/elf64lriscv.x"
sh tools/bootstrap/tests/check-userland-elf.sh "$tools" "$world$PWD" RISC-V "$tmp"
