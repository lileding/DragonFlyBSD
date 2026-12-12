#!/bin/sh
# The native entry uses the in-tree image targets and the system makefs.
set -eu
# Only GCC 12 has an AArch64 backend in this tree.
test "$(sh build.sh -f Makefile.inc1 TARGET_ARCH=aarch64 -v _build_compilers)" = gcc120
for arch in x86_64 aarch64; do
	sh build.sh -N TARGET_ARCH=$arch world-image >/dev/null
	for target in bios-image uefi-image; do
		if [ "$arch" = x86_64 ] || [ "$target" = uefi-image ]; then
			sh build.sh -N TARGET_ARCH=$arch "$target" >/dev/null
		elif sh build.sh -N TARGET_ARCH=$arch "$target" >/dev/null 2>&1; then
			echo "Unexpected $target on $arch" >&2
			exit 1
		fi
	done
done
# The layout helpers must use native headers, even on a cross target.
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export MAKEOBJDIRPREFIX=$tmp
sh build.sh -m "$PWD/share/mk" -f Makefile.inc1 -f tools/bootstrap/mk/image.mk \
    TARGET_ARCH=x86_64 _image-tools _pc-boot _uefi-boot
for prog in pc-boot uefi-boot; do
	test -x "$tmp/bootstrap$PWD/bin/$prog.nx"
done
# Keep the host bootstrap tools when installworld descends into target initrd.
sh build.sh -N -f Makefile.inc1 TARGET_ARCH=aarch64 DESTDIR="$tmp" \
    -DNO_BACKUP installworld >"$tmp/install.log"
grep -q '/initrd; .*btools_x86_64/usr/bin:.*make -DWORLDINSTALL install' "$tmp/install.log"
