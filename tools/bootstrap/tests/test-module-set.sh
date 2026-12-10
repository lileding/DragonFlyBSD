#!/bin/sh
# Compare the installed module set with the build tree and validate each ELF.
set -eu
kernel=$1
modules=$2
tools=$3
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
find "$kernel$PWD/sys" -type f -name '*.ko' >"$tmp/paths"
while IFS= read -r file; do
	cmp "$file" "$modules/${file##*/}"
	echo "${file##*/}"
done <"$tmp/paths" >"$tmp/built"
sort -o "$tmp/built" "$tmp/built"
test -s "$tmp/built"
for file in "$modules"/*.ko; do
	echo "${file##*/}"
	"$tools/usr/bin/readelf" -h "$file" >"$tmp/header"
	grep -q 'Class:.*ELF64' "$tmp/header"
	grep -q 'Type:.*REL (Relocatable file)' "$tmp/header"
	grep -q 'Machine:.*Advanced Micro Devices X86-64' "$tmp/header"
done >"$tmp/installed"
sort -o "$tmp/installed" "$tmp/installed"
diff -u "$tmp/built" "$tmp/installed"
