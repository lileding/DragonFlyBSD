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
stage BSTRAPDIRS1=bin/chmod BSTRAPDIRS2=bin/cp _bootstrap-tools
stage -v NXLDFLAGS >flags
if grep -q -- '-static' flags; then
	echo "Host generators must not require static linking" >&2
	exit 1
fi
test -s "$tools$root/bin/chmod/.depend"
test -x "$tools/bin/chmod"
test -x "$tools/bin/cp"
