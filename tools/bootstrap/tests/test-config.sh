#!/bin/sh
# Run from the source root with an absolute path to the host config.
set -eu
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd sys/config
for kernel in VKERNEL64 X86_64_GENERIC; do
	dir="$tmp/$kernel"
	"$1" -d "$dir" "$PWD/$kernel"
	test -s "$dir/config.c"
	grep -Eq '^#define NNETGRAPH7_BLUETOOTH_UBTBCMFW [0-9]+$' \
	    "$dir/use_netgraph7_bluetooth_ubtbcmfw.h"
done
