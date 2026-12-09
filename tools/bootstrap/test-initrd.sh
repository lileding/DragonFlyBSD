#!/bin/sh
# Run after installworld, with DESTDIR pointing at the staged world.
set -eu
image=${DESTDIR:?}/boot/kernel/initrd.img.gz
gzip -t "$image"
tmp=$(mktemp)
trap 'rm -f "$tmp"' EXIT
gzip -dc "$image" >"$tmp"
test "$(od -An -tx4 -j 9564 -N 4 "$tmp" | tr -d ' ')" = 00011954
