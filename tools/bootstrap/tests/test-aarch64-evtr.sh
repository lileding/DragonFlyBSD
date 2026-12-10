#!/bin/sh
set -eu
tools=$1
world=$2
out=$3
export OBJFORMAT_PATH="$tools" PATH="$tools/usr/bin:$PATH"
export CCVER=gcc120 LDVER=ld.bfd BINUTILSVER=binutils234
cc -nostdinc -isystem "$world/usr/include" -B"$world/usr/lib/" \
    -B"$world/usr/lib/gcc120/" -L"$world/usr/lib" -O2 -fno-builtin \
    -static -o "$out" -x c - -levtr <<'C'
#include <sys/types.h>
#include <evtr.h>
#include <string.h>

int
main(void)
{
	struct __attribute__((packed)) {
		int value;
		const char *name;
		long count;
		float ratio;
	} data = { -3, "cpu", 4294967297L, 1.5f };
	struct evtr_event event = {
		.fmt = "%d %s %ld %.1f %%",
		.fmtdata = &data,
		.fmtdatalen = sizeof(data)
	};
	char buf[64];

	evtr_event_data(&event, buf, sizeof(buf));
	if (strcmp(buf, "-3 cpu 4294967297 1.5 %") != 0)
		return 1;
	--event.fmtdatalen;
	evtr_event_data(&event, buf, sizeof(buf));
	return buf[0] != 0;
}
C
