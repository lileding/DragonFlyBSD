#!/bin/sh
# Run after building world and both full kernels. Use a fresh image directory.
set -eu
make=$1
out=$2
tests=tools/bootstrap/tests
sh "$tests/test-image-platform.sh" "$make"
for dir in '' / relative; do
	if "$make" -N TARGET_ARCH=x86_64 IMAGEDIR="$dir" world-image >/dev/null 2>&1; then
		echo "Accepted invalid IMAGEDIR '$dir'" >&2
		exit 1
	fi
done
for kind in modules world bios uefi; do
	sh build.sh TARGET_ARCH=x86_64 IMAGEDIR="$out" "$kind-image"
done
sh "$tests/check-images.sh" "$make" "$out"
