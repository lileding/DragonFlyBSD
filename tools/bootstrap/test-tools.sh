#!/bin/sh
# Check host linking and dependency generation in a private Darwin build.
set -eu
root=$1
make=$2
export MAKEOBJDIRPREFIX="$PWD/objects"
export CC=${HOST_CC:-cc}
unset MACHINE_PLATFORM HOST_BINUTILSVER TARGET TARGET_PLATFORM
stage()
{
	"$make" -C "$root" -f Makefile.inc1 TARGET_ARCH=x86_64 "$@"
}

stage _mtreetmp
tools=$(stage -v BTOOLSDEST)
world=$(stage -v WORLDDEST)
test -d "$world/usr/include/sys"
test -d "$tools/usr/obj"
# Override per-tool defaults such as NOSHARED?=yes in gzip.
stage -v BMAKE -v XMAKE >commands
if [ "$(grep -c 'NOSHARED=no' commands)" -ne 2 ]; then
	echo "Host tools must not require static linking" >&2
	exit 1
fi
# A caller-provided optimization level must not hide the compatibility header.
export CFLAGS=-O2
# Exercise alignment and stat fields (cpdup), __DECONST (m4) and NELEM (gzip).
stage BSTRAPDIRS1="bin/chmod bin/cp bin/cpdup usr.bin/yacc usr.bin/m4" \
    BSTRAPDIRS2=usr.bin/gzip _bootstrap-tools
stage -v NXLDFLAGS >flags
if grep -q -- '-static' flags; then
	echo "Host generators must not require static linking" >&2
	exit 1
fi
test -s "$tools$root/bin/chmod/.depend"
test -x "$tools/bin/chmod"
test -x "$tools/bin/cp"
test -x "$tools/bin/cpdup"
test -x "$tools/usr/bin/m4"
test -x "$tools/usr/bin/gzip"
grep -q 'compat/darwin.h' "$tools$root/bin/cpdup/.depend"
stage -v WMAKE >world-command
if grep -q 'compat/darwin.h' world-command; then
	echo "Darwin compatibility header leaked into world" >&2
	exit 1
fi
