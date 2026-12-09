#!/bin/sh
# From the source root after buildworld, with the same MAKEOBJDIRPREFIX.
# Usage: sh tools/bootstrap/vkernel-image.sh /absolute/path/to/bmake output-dir
# For an isolated vkernel console only. The default root password is empty.
set -eu
: "${MAKEOBJDIRPREFIX:?}"
. tools/bootstrap/stage-world.sh
printf '/dev/vkd0\t/\tufs\trw\t1 1\nproc\t/proc\tprocfs\trw\t0 0\n' >"$DESTDIR/etc/fstab"
umask 077
"$tools/usr/sbin/makefs" -N "$PWD/etc" -F "$out/world.spec" \
    -t ffs -o version=1 -s 2g "$out/world.ufs" "$DESTDIR"
