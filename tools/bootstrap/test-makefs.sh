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
printf '. type=dir flags=xlink\n..\n' >"$tmp/spec"
"$1" -F "$tmp/spec" -s 16m "$tmp/flags" "$tmp/root"
block=$(od -An -tu4 -j 8208 -N 4 "$tmp/flags")
fragment=$(od -An -tu4 -j 8244 -N 4 "$tmp/flags")
offset=$((block * fragment + 2 * 128 + 100))
test "$(od -An -tu4 -j "$offset" -N 4 "$tmp/flags" | tr -d ' ')" = 256
