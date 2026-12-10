#!/bin/sh
# Exercise stage zero outside the source tree.
set -eu
root=$(CDPATH= cd -P "$(dirname "$0")/../../.." && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/dfmake.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
cd -P "$work"
unset MACHINE MACHINE_ARCH MACHINE_PLATFORM MAKEFLAGS MAKESYSPATH
unset HOST_BINUTILSVER CC CXX
export MAKEOBJDIRPREFIX="$PWD/obj"
"$root/tools/bootstrap/build.sh" >path
make=$(cat path)
test -x "$make"
. "$root/contrib/bmake/VERSION"
arch=$(uname -m)
case "$arch" in
arm64) arch=aarch64 ;;
esac
host=$(uname -s)
platform=$(echo "$host" | tr '[:upper:]' '[:lower:]')
"$make" -f /dev/null -V .MAKE.VERSION -V .MAKE.OS -V MACHINE_ARCH \
    -V MACHINE_PLATFORM -V HOST_BINUTILSVER -V MAKEOBJDIRPREFIX >actual
printf '%s\n' "$_MAKE_VERSION" "$host" "$arch" "$platform" system \
    "$MAKEOBJDIRPREFIX" >expected
diff -u expected actual

cp "$root/tools/bootstrap/tests/recursive.mk" Makefile
unset MAKEOBJDIRPREFIX
PATH=/usr/bin:/bin "$make" -j2 check
(
	cd "$root"
	"$make" TARGET_ARCH=x86_64 WMAKE_TGTS_OVERRIDE=_bwinit buildworld >"$work/log"
	grep -q "starting buildworld target" "$work/log"
	grep -q "buildworld target complete" "$work/log"
	MACHINE=foreign MACHINE_ARCH=x86_64 "$make" TARGET_ARCH=x86_64 \
	    -v TARGET -v TARGET_PLATFORM -v BTOOLSDEST >"$work/actual"
)
printf '%s\n' x86_64 pc64 "$PWD/obj$root/btools_x86_64" >expected
diff -u expected actual
