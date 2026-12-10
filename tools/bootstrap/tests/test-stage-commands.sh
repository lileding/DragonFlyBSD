#!/bin/sh
# Run in the disposable bootstrap-tools test directory.
set -eu
bin=$1
printf 'abc' | "$bin/../../bin/dd" obs=8 conv=osync >padded 2>dd.log
printf 'abc\000\000\000\000\000' | cmp - padded
printf 'z\na\na\n' >unsorted
"$bin/env" LC_ALL=C "$bin/sort" -u unsorted </dev/null >actual
printf 'a\nz\n' | cmp - actual

# Each object list lookup needs a fresh temporary makefile.
mkdir alpha beta
for prog in alpha beta; do
	echo "PROG=$prog" >"$prog/Makefile"
done
printf 'srcdirs %s\nprogs alpha beta\n' "$PWD" >probe.conf
MAKE="$2" "$bin/crunchgen" -fq probe.conf
grep -q 'alpha.o' probe.cache
grep -q 'beta.o' probe.cache
