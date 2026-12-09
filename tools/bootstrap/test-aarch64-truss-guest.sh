#!/bin/sh
# Run the cross-linked truss fixture in an isolated DragonFly guest.
set -eu
fixture=$1
case $fixture in /*) ;; *) fixture=$PWD/$fixture ;; esac
dir=$(mktemp -d /tmp/truss.XXXXXX)
cd "$dir"
mkdir 1
"$fixture" > trace.out
grep -q 'close(42).*4294967297 (0x100000001)' trace.out
test "$(grep -c 'close(42).*ERR#9' trace.out)" = 2
