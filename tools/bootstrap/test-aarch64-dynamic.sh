#!/bin/sh
# Build a dynamic executable and a module for the isolated vkernel guest.
set -eu
tools=$1
world=$2
out=$3
export OBJFORMAT_PATH="$tools" PATH="$tools/usr/bin:$PATH"
export CCVER=gcc120 LDVER=ld.bfd BINUTILSVER=binutils234
mkdir -p "$out"
obj=$world$PWD
cp "$obj/lib/libm/libm.so.4" "$obj/lib/libc/libc.so.8" "$out/"
cp "$obj/libexec/rtld-elf/ld-elf.so.2" "$out/"
set -- -nostdinc -isystem "$world/usr/include" -B"$world/usr/lib/" \
    -B"$world/usr/lib/gcc120/" -L"$obj/lib/libc" -L"$world/usr/lib" -O2
cc "$@" -fPIC -shared -fno-builtin -L"$obj/lib/libm" -o "$out/plugin.so" -x c - -lm <<'C'
#include <math.h>
static __thread int counter = 40;
int next(void) { return ++counter + (int)sqrt(81.0) - 9; }
C
cc "$@" -Wl,--dynamic-linker=/mnt/dyn/ld-elf.so.2 -o "$out/hello" -x c - <<'C'
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
static __thread volatile int value = 17;
static int initialized;
__attribute__((constructor)) static void init(void) { initialized = value; }
int main(int argc, char **argv) {
	if (argc != 2 || strcmp(argv[1], "test") || initialized != 17)
		return 1;
	puts("dynamic hello");
	void *handle = dlopen("/mnt/dyn/plugin.so", RTLD_NOW);
	if (!handle) { puts(dlerror()); return 2; }
	int (*next)(void) = (int (*)(void))dlsym(handle, "next");
	if (!next || next() != 41 || next() != 42 || value != 17)
		return 3;
	if (dlclose(handle)) return 4;
	puts("dynamic TLS OK");
	return 0;
}
C
readelf -d "$out/hello" | grep -q 'NEEDED.*libc.so.8'
readelf -Wr "$out/plugin.so" | grep -q R_AARCH64_TLSDESC
readelf -Wl "$out/hello" | grep -q " TLS "
readelf -Wr "$out/libc.so.8" | grep -q R_AARCH64_TLS_TPREL64
for symbol in fpgetround fpsetround fpgetmask fpsetmask fpgetsticky fpsetsticky \
    sbrk _setjmp _longjmp setjmp longjmp sigsetjmp siglongjmp; do
    readelf -W --dyn-syms "$out/libc.so.8" | grep -q " $symbol@@DF404.0"
done
readelf -d "$out/plugin.so" | grep -q 'NEEDED.*libm.so.4'
