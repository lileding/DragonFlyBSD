#!/bin/sh
# Run from any directory, without an installed BSD make.
set -eu

root=$(CDPATH= cd -P "$(dirname "$0")/../.." && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/dfmake.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
(
	cd "$work"
	"$root/tools/bootstrap/bmake.sh" "host"
	make="$PWD/host/bmake"
	. "$root/contrib/bmake/VERSION"
	version=$(awk '$1 == "#define" && $2 == "__DragonFly_version" {
		print $3
	}' "$root/sys/sys/param.h")
	release=$((version / 100000)).$((version % 100000 / 100))
	arch=$(uname -m)
	case "$arch" in
	arm64) arch=aarch64 ;;
	esac
	unset MACHINE MACHINE_ARCH MAKEFLAGS MAKEOBJDIRPREFIX
	cat >Makefile <<'MAKE'
all: .MAKE first second
	@${.MAKE} -r child
first second:
	@echo ${.TARGET} > ${.TARGET}
child:
	@cat first second >actual
MAKE
	"$make" -r -V .MAKE.VERSION -V .MAKE.DF.VERSION -V .MAKE.DF.OSREL \
	    -V .MAKE.OS -V MACHINE_ARCH >actual
	printf '%s\n' "$_MAKE_VERSION" "$version" "$release" "$(uname -s)" \
	    "$arch" >expected
	diff -u expected actual
	MACHINE_ARCH=override "$make" -r -V MACHINE_ARCH >actual
	echo override >expected
	diff -u expected actual
	rm actual
	"$make" -r -j2 all
	printf 'first\nsecond\n' >expected
	# The recursive make must have consumed both prerequisites.
	diff -u expected actual
	if [ "$(uname -s)" != DragonFly ]; then
		sh "$root/tools/bootstrap/test-host.sh" "$root" "$make"
		if [ "$(uname -s)" = Darwin ]; then
			sh "$root/tools/bootstrap/test-tools.sh" "$root" "$make"
		fi
	fi
)
