#!/bin/sh
# A shared prefix may not mix host binaries or reuse stale compiler flags.
set -eu
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
export MAKEOBJDIRPREFIX="$work/obj"
build() {
	sh build.sh -C tools/bootstrap -j4
}
build >"$work/first"
build >"$work/second"
if grep -q ' -c ' "$work/second"; then exit 1; fi
CFLAGS=-O1 sh build.sh -C tools/bootstrap -j4 >"$work/changed"
grep -q ' -c ' "$work/changed"
bin=$MAKEOBJDIRPREFIX/bootstrap$PWD/bin
printf 'Foreign cpu cc\n' >"$bin/bmake.config"
if build >"$work/log" 2>&1; then exit 1; fi
grep -q MAKEOBJDIRPREFIX "$work/log"
