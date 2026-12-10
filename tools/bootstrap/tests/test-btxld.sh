#!/bin/sh
# Check both 32-bit image formats without running boot code.
set -eu
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
printf 'loader' >loader
printf '\353\016BTX\001\000\000\000\000\020\000\000\000\000\000' >btx
printf 'client' >client
for format in elf aout; do
	"$1" -b btx -l loader -f "$format" -o "$format" client
done
"$2" -h elf >header
grep -q ELF32 header
grep -q 'Intel 80386' header
printf '\013\001\000\000\000\020\000\000\000\020\000\000' >expected
dd if=aout bs=1 count=12 2>/dev/null | cmp expected -
test "$(wc -c <aout)" -eq 12288
dd if=aout bs=4096 skip=1 2>/dev/null | head -c 6 | cmp loader -
tail -c 6 elf | cmp client -
