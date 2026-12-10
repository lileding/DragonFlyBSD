#!/bin/sh
set -eu
tools=$1
out=$2
export OBJFORMAT_PATH=$tools PATH="$tools/usr/bin:$PATH"
export CCVER=gcc120 LDVER=ld.bfd BINUTILSVER=binutils234
for mode in static dynamic; do
	link=
	[ "$mode" != static ] || link=-static
	cc $link -O2 -Wall -Wextra -Werror -pthread -o "$out-$mode" \
	    "$(dirname "$0")/test-riscv64-userland.c"
	"$tools/usr/bin/readelf" -n "$out-$mode" | grep -q DragonFly
done
"$tools/usr/bin/readelf" -l "$out-dynamic" | grep -q '/libexec/ld-elf.so.2'
