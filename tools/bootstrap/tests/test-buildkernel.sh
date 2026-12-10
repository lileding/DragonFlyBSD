#!/bin/sh
# Check the artifacts from dfmake TARGET_ARCH=x86_64 KERNCONF=VKERNEL64 buildkernel.
set -eu
make=$1
stage() {
	"$make" TARGET_ARCH=x86_64 KERNCONF=VKERNEL64 -DNO_ALTCOMPILER -v "$1"
}
obj=${2:-$(stage KRNLOBJDIR)}/VKERNEL64
tools=$(stage CTOOLSDEST)
test -f "$obj/.buildkernel_run"
test -s "$obj/.depend"
test -x "$obj/kernel.stripped"
test -s "$obj/kernel.debug"
grep -q '^MACHINE_PLATFORM=vkernel64$' "$obj/Makefile"
grep -q '^MACHINE_ARCH=x86_64$' "$obj/Makefile"
grep -Fq -e '-pthread -I${DESTDIR}/usr/include' "$obj/Makefile"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
"$tools/usr/bin/readelf" -h -l -d "$obj/kernel.stripped" >"$tmp/elf"
grep -q 'Advanced Micro Devices X86-64' "$tmp/elf"
grep -q 'Requesting program interpreter: /libexec/ld-elf.so.2' "$tmp/elf"
grep -q 'NEEDED.*libc.so' "$tmp/elf"
grep -q 'NEEDED.*libpthread.so' "$tmp/elf"
if grep -E '/opt/homebrew/|MacOSX[^/]*\.sdk/' "$obj/.depend"; then
	echo 'Host headers in kernel dependencies' >&2
	exit 1
fi
