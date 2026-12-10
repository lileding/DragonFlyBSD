#!/bin/sh
# Check a default VKERNEL64 build and the separate module image.
set -eu
make=$1
out=$2
obj=${3:-$("$make" TARGET_ARCH=x86_64 -v KRNLOBJDIR)}
tools=$("$make" TARGET_ARCH=x86_64 -v CTOOLSDEST)
sh tools/bootstrap/tests/test-buildkernel.sh "$make" "$obj"
kernel=$obj/VKERNEL64
modules=$out/modules/root/modules
cmp "$kernel/kernel.stripped" "$out/modules/root/boot/kernel/kernel"
test "$(od -An -tx4 -j 9564 -N 4 "$out/modules.img" | tr -d ' ')" = 00011954
for name in vdisk vcd vke crypto libiconv netgraph udf if_disc; do
	test -s "$modules/$name.ko"
done
sh tools/bootstrap/tests/test-module-set.sh "$kernel" "$modules" "$tools"
