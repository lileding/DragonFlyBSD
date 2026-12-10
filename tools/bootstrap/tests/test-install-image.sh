#!/bin/sh
# Verify the first file inode in a minimal UFS1 image.
set -eu
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/root"
export DFLY_INSTALL_META=1
if "$1" -U -N etc -f invalid /dev/null "$tmp/invalid" 2>/dev/null; then
	echo "Accepted unknown file flags" >&2
	exit 1
fi
"$1" -U -N etc -o daemon -g operator -m 4555 -f schg /dev/null "$tmp/root/test"
test ! -u "$tmp/root/test"
"$2" -t ffs -o version=1 -s 16m "$tmp/ufs" "$tmp/root"
word() {
    od -An -tu4 -j "$1" -N 4 "$tmp/ufs" | tr -d ' '
}
inode=$(($(word 8208) * $(word 8244) + 3 * 128))
test "$(od -An -to2 -j "$inode" -N 2 "$tmp/ufs" | tr -d ' ')" = 104555
test "$(word $((inode + 112)))" = 1
test "$(word $((inode + 116)))" = 5
test "$(word $((inode + 100)))" = 131072
