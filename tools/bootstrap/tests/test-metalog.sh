#!/bin/sh
# Parallel installs share a log. Only surviving paths belong in the image.
set -eu
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
root=$tmp/root
log=$tmp/METALOG
mkdir "$root"
stage() {
	"$installer" -U -T "$log" -D "$root" "$@"
}
installer=$1
stage -d -m 1777 -f xlink,nodump "$root/dir"
stage -m 444 /dev/null "$root/dir/../dir/./a b#"
stage -ls 'a b#' "$root/dir/sym"
stage -lh "$root/dir/a b#" "$root/dir/hard"
touch "$root/generated"
i=0
pids=
while [ "$i" -lt 32 ]; do
	stage -m 640 /dev/null "$root//dir/file$i" &
	pids="$pids $!"
	i=$((i+1))
done
for pid in $pids; do wait "$pid"; done
test "$(wc -l <"$log")" -eq 36
sh tools/bootstrap/image/metalog.sh "${1%/*}/mtree" "$root" "$log" >"$tmp/spec"
grep -Fx './dir type=dir uid=0 gid=0 mode=01777 flags=nodump,xlink' "$tmp/spec"
grep -Fx './dir/a\040b\043 type=file uid=0 gid=0 mode=0444' "$tmp/spec"
grep -F 'link=a\040b\043' "$tmp/spec"
grep -Fx './dir/hard type=file' "$tmp/spec"
grep -F './generated type=file' "$tmp/spec"
test "$(grep -c '^./dir/file[0-9]* type=file uid=0 gid=0 mode=0640$' "$tmp/spec")" = 32
"${1%/*}/makefs" -F "$tmp/spec" -s 16m "$tmp/ufs" "$root"
sh tools/bootstrap/image/metalog.sh "${1%/*}/mtree" "$root/dir" "$log" ./dir >"$tmp/subtree"
grep -Fx '. type=dir uid=0 gid=0 mode=01777 flags=nodump,xlink' "$tmp/subtree"
grep -Fx './a\040b\043 type=file uid=0 gid=0 mode=0444' "$tmp/subtree"
