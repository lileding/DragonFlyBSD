#!/bin/sh
# Check public options independently of the build host's default architecture.
set -eu
root=$(CDPATH= cd -P "$(dirname "$0")/../../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
export MAKEOBJDIRPREFIX="$work/obj"
build() {
	sh "$root/build.sh" "$@"
}
HOST_CC=no-such-compiler sh "$root/build.sh" --help >usage
grep -q TARGET_ARCH usage
test ! -e "$MAKEOBJDIRPREFIX"
if HOST_CC=no-such-compiler sh "$root/build.sh" --check >log 2>&1; then exit 1; fi
grep -q 'HOST_CC.*no-such-compiler' log
if HOST_CC=false sh "$root/build.sh" --check >log 2>&1; then exit 1; fi
grep -q HOST_CC log
if HOST_CXX=false sh "$root/build.sh" --check >log 2>&1; then exit 1; fi
grep -q HOST_CXX log
build --check
test ! -e "$MAKEOBJDIRPREFIX"
test "$(build -j2 -C bin/cat -v PROG)" = cat
test "$(build -C bin/cat -j2 -v PROG)" = cat
echo 'VALUE=selected' >custom.mk
test "$(build -j2 -f "$work/custom.mk" -v VALUE)" = selected
test "$(build TARGET_ARCH=x86_64 -v TARGET_PLATFORM)" = pc64
grep -q 'TARGET_ARCH=aarch64 crossworld' usage
test "$(build TARGET_ARCH=aarch64 -v TARGET_PLATFORM)" = arm64
grep -q 'TARGET_ARCH=aarch64 buildworld' usage
test "$(build TARGET_ARCH=aarch64 -v TARGET_PLATFORM buildworld)" = arm64
test "$(build TARGET_ARCH=aarch64 -v KERNCONF buildkernel)" = ARM64_GENERIC
if build TARGET_ARCH=riscv64 -v TARGET_ARCH kernel-check >log 2>&1; then exit 1; fi
grep -q riscv64 log
test "$(build TARGET_ARCH=riscv64 -v TARGET_PLATFORM buildworld)" = riscv64
grep -q riscv64 usage
# A defaulted target is not inherited through the command line.
test "$(build -v XMAKEENV | tr ' ' '\n' | grep '^TARGET_ARCH=')" = \
    "TARGET_ARCH=$(build -v TARGET_ARCH)"
