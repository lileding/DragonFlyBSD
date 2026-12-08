#!/bin/sh
# Called by test-bmake.sh in its temporary directory.
set -eu
root=$1
make=$2
export MAKEOBJDIRPREFIX="$PWD/objects"
unset MACHINE_PLATFORM HOST_BINUTILSVER TARGET TARGET_PLATFORM
host=$(uname -s)
platform=$(echo "$host" | tr '[:upper:]' '[:lower:]')
"$make" -C "$root" -f Makefile.inc1 TARGET_ARCH=x86_64 buildworld \
    -V CROSSBUILD_HOST -V MACHINE_PLATFORM -V HOST_BINUTILSVER \
    -V TARGET -V TARGET_PLATFORM >actual
printf '%s\n' "$host" "$platform" system x86_64 pc64 >expected
diff -u expected actual

# Matching CPU architectures must not leak the host's machine name.
MACHINE=foreign MACHINE_ARCH=x86_64 MACHINE_PLATFORM=pc64 \
    "$make" -C "$root" -f Makefile.inc1 TARGET_ARCH=x86_64 \
    -V TARGET -V MACHINE_PLATFORM >actual
printf 'x86_64\npc64\n' >expected
diff -u expected actual

# Exercise the real top-level dispatch without running any build stages.
"$make" -C "$root" TARGET_ARCH=x86_64 WMAKE_TGTS_OVERRIDE=_bwinit \
    buildworld >actual
grep -q 'starting buildworld target' actual
PATH="${make%/*}:$PATH" bmake -C "$root" -n TARGET_ARCH=x86_64 buildworld >actual
grep -Fq "$make -m $root/share/mk -f Makefile.inc1 buildworld" actual
"$make" -C "$root" -f Makefile.inc1 TARGET_ARCH=x86_64 \
    -v STRICTTMPPATH >paths
PATH=$(cat paths) make -r -f /dev/null -V .MAKE.VERSION >actual
"$make" -r -f /dev/null -V .MAKE.VERSION >expected
diff -u expected actual

# A pre-existing directory must not be treated as a link destination.
mkdir -p conflict/make
if sh "$root/tools/bootstrap/bmake.sh" conflict >log 2>&1; then
	echo "Unexpected success with a conflicting make directory" >&2
	exit 1
fi
test ! -L conflict/make/bmake
