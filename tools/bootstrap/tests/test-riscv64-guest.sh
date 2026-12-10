#!/bin/sh
# Run inside the vkernel with binmisc registered and a writable guest /tmp.
set -eu
chroot "${1:?expected the mounted RISC-V root}" /bin/sh -se <<'GUEST'
PATH=/bin:/usr/bin:/sbin:/usr/sbin
export PATH
test "$(cc -dumpmachine)" = riscv64-pc-dragonflybsd
test "$(/rescue/sh -c 'echo $((6 * 7))')" = 42
tmp=$(mktemp -d /tmp/rv64.XXXXXXXX)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
cat >hello.c <<'C'
#include <stdio.h>
#if !defined(__DragonFly__) || __riscv_xlen != 64 || !defined(__riscv_float_abi_double)
#error Expected the DragonFly RV64 LP64D ABI
#endif
int main(void) { return puts("DragonFly RV64") < 0; }
C
cc hello.c -o hello
test "$(./hello)" = "DragonFly RV64"
cc -static hello.c -o hello-static
test "$(./hello-static)" = "DragonFly RV64"
echo 'int main() { try { throw 42; } catch (int n) { return n != 42; } }' >eh.cc
c++ eh.cc -o eh
./eh
echo "RISCV64 guest GCC OK"
GUEST
