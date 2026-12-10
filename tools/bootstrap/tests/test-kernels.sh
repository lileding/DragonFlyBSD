#!/bin/sh
# Check both complete kernel builds before staging either image.
set -eu
make=$1
obj=$("$make" TARGET_ARCH=x86_64 -v KRNLOBJDIR)
tools=$("$make" TARGET_ARCH=x86_64 -v CTOOLSDEST)
sh tools/bootstrap/tests/test-buildkernel.sh "$make" "$obj"
for conf in VKERNEL64 X86_64_GENERIC; do
	kernel=$obj/$conf
	test -f "$kernel/.buildkernel_run"
	test -s "$kernel/kernel.debug"
	if grep -Eq '/opt/homebrew/|MacOSX[^/]*\.sdk/|/usr/include/aarch64-linux-gnu/' "$kernel/.depend"; then
		echo "Host headers in $conf dependencies" >&2
		exit 1
	fi
	"$tools/usr/bin/readelf" -h "$kernel/kernel.stripped" | grep -q 'Advanced Micro Devices X86-64'
	find "$kernel$PWD/sys" -name '*.ko' -type f | grep -q '/libiconv.ko$'
done
grep -qx 'MACHINE_PLATFORM=pc64' "$kernel/Makefile"
