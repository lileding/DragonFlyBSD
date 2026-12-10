#!/bin/sh
# Exercise the default RV64GC/LP64D ABI without target startup files or libc.
set -eu
tools=$1
out=$2
bin=$tools/usr/bin
export OBJFORMAT_PATH=$tools PATH="$bin:$PATH"
export CCVER=gcc120 LDVER=ld.bfd BINUTILSVER=binutils234
test "$("$bin/cc" -dumpmachine)" = riscv64-pc-dragonflybsd
"$bin/cc" -O2 -nostdlib -static -ffreestanding -fno-stack-protector \
    -x c -o "$out" - <<'C'
#if !defined(__DragonFly__) || __riscv_xlen != 64 || !defined(__riscv_float_abi_double) || !defined(__riscv_compressed) || __GNUC__ != 12
#error Unexpected target ABI
#endif
void
_start(void)
{
	static const char message[] = "DragonFly riscv64 GCC OK\n";
	register long result __asm__("a0") = 1;
	register const char *buffer __asm__("a1") = message;
	register long size __asm__("a2") = sizeof(message) - 1;
	register long number __asm__("t0") = 4;

	__asm__ volatile("ecall" : "+r"(result), "+r"(number), "+r"(buffer)
	    : "r"(size) : "memory");
	result = number != 0 || result != sizeof(message) - 1;
	number = 1;
	__asm__ volatile("ecall" : : "r"(result), "r"(number) : "memory");
	__builtin_unreachable();
}
C
"$bin/readelf" -h "$out" | grep -Eq 'Flags:.*RVC, double-float ABI'
