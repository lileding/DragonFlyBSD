#!/bin/sh
# Build a small UFS1 volume and check the superblock on the Darwin host.
set -eu
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/root"
printf 'DragonFly\n' >"$tmp/root/data"
ln "$tmp/root/data" "$tmp/root/other"
ln -s data "$tmp/root/link"
"$1" -t ffs -o version=1 -s 16m "$tmp/ufs" "$tmp/root"
test "$(wc -c <"$tmp/ufs")" -eq 16777216
test "$(od -An -tx4 -j 9564 -N 4 "$tmp/ufs" | tr -d ' ')" = 00011954
