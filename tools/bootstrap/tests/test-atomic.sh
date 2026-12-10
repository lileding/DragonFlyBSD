#!/bin/sh
set -eu
tools=$1
world=$2
out=$3
export OBJFORMAT_PATH="$tools" PATH="$tools/usr/bin:$PATH"
export CCVER=gcc120 LDVER=ld.bfd BINUTILSVER=binutils234
cc -nostdinc -isystem "$world/usr/include" -B"$world/usr/lib/" \
    -B"$world/usr/lib/gcc120/" -L"$world/usr/lib" -O2 -fno-builtin \
    -static -o "$out" -x c - -latomic <<'C'
typedef unsigned __int128 wide;
static wide value;

int
main(void)
{
	unsigned char byte = 0x20;
	unsigned short halfword = 0x101;
	if (__atomic_fetch_or(&byte, 3, __ATOMIC_SEQ_CST) != 0x20 || byte != 0x23)
		return 4;
	if (__atomic_exchange_n(&halfword, 3, __ATOMIC_SEQ_CST) != 0x101 ||
	    halfword != 3)
		return 5;
	wide start = (wide)1 << 100;
	wide expected = 0;

	__atomic_store_n(&value, start, __ATOMIC_RELEASE);
	if (__atomic_compare_exchange_n(&value, &expected, 1, 0,
	    __ATOMIC_SEQ_CST, __ATOMIC_RELAXED) || expected != start)
		return 1;
	if (!__atomic_compare_exchange_n(&value, &expected, start + 1, 0,
	    __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
		return 2;
	if (__atomic_fetch_add(&value, 2, __ATOMIC_SEQ_CST) != start + 1)
		return 3;
	return __atomic_load_n(&value, __ATOMIC_ACQUIRE) != start + 3;
}
C
