#!/bin/sh
# Verify the first file inode in a minimal UFS1 image.
set -eu
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/root"
installer=$1
log=$tmp/METALOG
stage() {
    "$installer" -U -D "$tmp/root" -T "$log" -N etc "$@"
}
if stage -f invalid /dev/null "$tmp/root/invalid" 2>/dev/null; then
	echo "Accepted unknown file flags" >&2
	exit 1
fi
stage -M -m 600 /dev/null "$tmp/root/test"
stage -m 600 /dev/null "$tmp/root/stale"
rm "$tmp/root/stale"
stage -o daemon -g operator -m 4555 -f schg /dev/null "$tmp/root/test"
test ! -u "$tmp/root/test"
ln "$tmp/root/test" "$tmp/root/alias"
sh tools/bootstrap/image/metalog.sh "${1%/*}/mtree" "$tmp/root" "$log" >"$tmp/spec"
test "$(grep -c '^./test ' "$tmp/spec")" = 1
if grep -q stale "$tmp/spec"; then
	echo "Removed file present in image specification" >&2
	exit 1
fi
"$2" -F "$tmp/spec" -t ffs -o version=1 -s 16m "$tmp/ufs" "$tmp/root"
word() {
    od -An -tu4 -j "$1" -N 4 "$tmp/ufs" | tr -d ' '
}
inode=$(($(word 8208) * $(word 8244) + 3 * 128))
test "$(od -An -to2 -j "$inode" -N 2 "$tmp/ufs" | tr -d ' ')" = 104555
test "$(od -An -tu2 -j "$((inode + 2))" -N 2 "$tmp/ufs" | tr -d ' ')" = 2
test "$(word $((inode + 112)))" = 1
test "$(word $((inode + 116)))" = 5
test "$(word $((inode + 100)))" = 131072
