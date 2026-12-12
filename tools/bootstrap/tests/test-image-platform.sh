#!/bin/sh
# A platform without pc64 boot support must not inherit its disk layout.
set -eu
make=$1
for kind in bios uefi modules; do
	if "$make" -N TARGET_ARCH=x86_64 TARGET_PLATFORM=probe "$kind-image" >/dev/null 2>&1; then
		echo "Unexpected $kind image on a non-pc64 platform" >&2
		exit 1
	fi
	if [ "$kind" != uefi ] && "$make" -N TARGET_ARCH=aarch64 "$kind-image" >/dev/null 2>&1; then
		echo "Unexpected $kind image on aarch64" >&2
		exit 1
	fi
done
"$make" -N TARGET_ARCH=x86_64 TARGET_PLATFORM=probe world-image >/dev/null
"$make" -N TARGET_ARCH=aarch64 world-image uefi-image image-check >/dev/null
