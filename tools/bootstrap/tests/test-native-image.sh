#!/bin/sh
# The native entry uses the in-tree image targets and the system makefs.
set -eu
# The pc64 disk layouts use native makefs and install.
for target in world-image bios-image uefi-image; do
	sh build.sh -N TARGET_ARCH=x86_64 "$target" >/dev/null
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
sh build.sh -N -f Makefile.inc1 TARGET_ARCH=x86_64 DESTDIR="$tmp" \
    -DNO_BACKUP installworld >"$tmp/install.log"
grep -q '/initrd; .*btools_x86_64/usr/bin:.*make -DWORLDINSTALL install' "$tmp/install.log"
