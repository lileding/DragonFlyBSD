#!/bin/sh
# Usage: sh tools/bootstrap/aarch64-image.sh /absolute/path/to/bmake output-dir
# Userland only. Use in an isolated guest; the root password is empty.
set -eu
: "${MAKEOBJDIRPREFIX:?}"
set -- "$1" "$2" aarch64
. tools/bootstrap/stage-world.sh
sh tools/bootstrap/test-aarch64-image.sh "$DESTDIR"
umask 077
"$tools/usr/sbin/makefs" -N "$PWD/etc" -F "$out/world.spec" \
    -t ffs -o version=1 -s 2g "$out/world.ufs" "$DESTDIR"
