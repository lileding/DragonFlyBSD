#!/bin/sh
# Validate a built world without installing it or executing target binaries.
set -eu
tools=$1
world=$2
obj=$world$PWD
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for test in headers libgcc libc pipe setjmp cxx evtr dynamic kvm truss ktrdump; do
	sh "tools/bootstrap/tests/test-aarch64-$test.sh" "$tools" "$world" "$tmp/$test"
done

for test in binary128-libm atomic; do
	sh "tools/bootstrap/tests/test-$test.sh" "$tools" "$world" "$tmp/$test"
done
sh tools/bootstrap/tests/check-userland-elf.sh "$tools" "$obj" AArch64 "$tmp"
