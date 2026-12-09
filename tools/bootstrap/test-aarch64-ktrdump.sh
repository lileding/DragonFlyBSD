#!/bin/sh
set -eu
tools=$1
world=$2
out=$3
export OBJFORMAT_PATH="$tools" PATH="$tools/usr/bin:$PATH"
export CCVER=gcc120 LDVER=ld.bfd BINUTILSVER=binutils234
cc -nostdinc -isystem "$world/usr/include" -B"$world/usr/lib/" \
    -B"$world/usr/lib/gcc120/" -L"$world/usr/lib" -O2 -static -o "$out" \
    -Iusr.bin/ktrdump -x c - -lkvm -levtr -ldevinfo <<'C'
#define main ktrdump_main
#include "ktrdump.c"
#undef main

int
main(void)
{
	struct {
		uint8_t c;
		uint16_t h;
		uint32_t i;
		uint64_t l;
		uint32_t extra[6];
	} __packed data = { 'A', 65535, 42, 0x100000001ULL, {1, 2, 3, 4, 5, 6} };
	const char *fmt = "%c %hu %u %llu %d %d %d %d %d %d";
	machine_va_list ap;
	char buf[80];

	if (va_list_from_blob(&ap, fmt, (char *)&data, sizeof(data)) != 0)
		return 1;
	int n = vsnprintf(buf, sizeof(buf), fmt, ap->args);
	va_list_cleanup(&ap);
	if (n < 0 || strcmp(buf, "A 65535 42 4294967297 1 2 3 4 5 6"))
		return 2;
	if (va_list_from_blob(&ap, fmt, (char *)&data, sizeof(data) - 1) == 0)
		return 3;
	return 0;
}
C
