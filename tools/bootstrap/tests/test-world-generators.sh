#!/bin/sh
# Check generated files and host executables in an x86_64 world.
set -eu
make=$1
obj=$("$make" TARGET_ARCH=x86_64 -v WORLDDEST)$PWD
tools=$("$make" TARGET_ARCH=x86_64 -v CTOOLSDEST)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
grep -q '^int const ftpErrListLength = sizeof(ftpErrList)' "$obj/lib/libftpio/ftperr.c"
test -s "$obj/lib/libncurses/libtic/libtic.na"
grep -q _nc_fallback2 "$obj/lib/libncurses/libncurses/fallback.c"
if [ "$(uname -s)" = Linux ]; then
	host_cc=$("$make" TARGET_ARCH=x86_64 -v HOST_CC)
	readelf -h "$host_cc" | grep Machine >"$tmp/host"
fi
for tool in gen/make_keys gen/make_hash tools/tic tools/infocmp; do
	program=$obj/lib/libncurses/$tool.nx
	case $(uname -s) in
	Linux)
		readelf -h "$program" | grep Machine >"$tmp/type"
		cmp "$tmp/type" "$tmp/host" ;;
	Darwin) file "$program" | grep -q Mach-O ;;
	esac
done
for tool in kdump truss; do
	grep -q '^#include <netproto/802_11/ieee80211_ioctl.h>' "$obj/usr.bin/$tool/ioctl.c"
done
for map in "$obj"/share/syscons/mapsmk/*.nx; do
	"$map" "$tmp/map"
	test "$(wc -c <"$tmp/map")" -eq 256
done
sh tools/bootstrap/tests/test-btxld.sh "$obj/stand/boot/pc32/btxld/btxld.nx" \
    "$tools/usr/bin/readelf"
for dir in lib/libncurses/libtic gnu/usr.bin/cc120/cc_tools/libiberty; do
	WORLDBUILD=1 "$make" -C "$dir" MACHINE_ARCH=x86_64 -f Makefile -f - check-nm <<'END'
check-nm:
	@test "$$NM" = /usr/bin/nm
END
done
# An inherited Homebrew library path can select a Mach-O archive for ELF.
LDFLAGS=-L/host/lib CPPFLAGS=-I/host/include "$make" -f tools/bootstrap/mk/world.mk \
    -f - TARGET_ARCH=x86_64 check-env <<'END'
check-env:
	@${WMAKEENV} /bin/sh -c 'test -z "$$LDFLAGS$$CPPFLAGS"'
END
# initrd supplies its own -m path, which also propagates to rescue tools.
WORLDBUILD=1 "$make" -C initrd MACHINE_ARCH=x86_64 -f Makefile -f - check-vi <<'END'
check-vi: .MAKE
	@cd ../usr.bin/vi/vidump && test "$$(${INITRD_MAKE} -v CC)" = "${HOST_CC}"
END
