#!/bin/sh
set -eu
tools=$1
world=$2
out=$3
export OBJFORMAT_PATH="$tools" PATH="$tools/usr/bin:$PATH"
export CCVER=gcc120 LDVER=ld.bfd BINUTILSVER=binutils234
cc -nostdinc -isystem "$world/usr/include" --sysroot="$world" -B"$world/usr/lib/" -B"$world/usr/lib/gcc120/" \
    -O2 -static -o "$out" -x c - <<'C'
#include <unistd.h>
#include <string.h>
#include <errno.h>

static __thread volatile int initialized = 37;
static __thread volatile int zeroed;

int
main(int argc, char **argv)
{
	static const char message[] = "DragonFly arm64 libc OK\n";

	if (initialized != 37 || zeroed != 0)
		return 3;
	zeroed = ++initialized;
	if (zeroed != 38)
		return 4;
	if (argc != 2 || strcmp(argv[1], "test") != 0)
		return 1;
	if (close(-1) != -1 || errno != EBADF)
		return 2;
	return write(1, message, sizeof(message) - 1) != sizeof(message) - 1;
}
C
readelf -n "$out" | grep -q DragonFly
