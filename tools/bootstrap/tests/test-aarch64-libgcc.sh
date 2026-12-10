#!/bin/sh
set -eu
tools=$1
world=$2
out=$3
export OBJFORMAT_PATH="$tools" PATH="$tools/usr/bin:$PATH"
export CCVER=gcc120 LDVER=ld.bfd BINUTILSVER=binutils234
cc -O2 -ffreestanding -nostdlib -static -fno-stack-protector -o "$out" \
    -x c - -x none "$world/usr/lib/gcc120/libgcc.a" <<'C'
static volatile unsigned __int128 dividend = (unsigned __int128)1 << 100;
static volatile unsigned __int128 divisor = (unsigned __int128)1 << 96;
static volatile long double left = 1.25L, right = 2.75L;

void
_start(void)
{
	register long status asm("x0") =
	    dividend / divisor != 16 || left + right != 4.0L;
	register long number asm("x8") = 1;

	asm volatile("svc #0" : : "r"(status), "r"(number) : "memory");
	__builtin_unreachable();
}
C
nm "$out" | grep -q ' T __udivti3$'
nm "$out" | grep -q ' T __addtf3$'
