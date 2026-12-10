#!/bin/sh
# Build an executable and a DSO to check both ways of addressing module TLS.
set -eu
tools=$1
out=$2
export OBJFORMAT_PATH=$tools PATH="$tools/usr/bin:$PATH"
export CCVER=gcc120 LDVER=ld.bfd BINUTILSVER=binutils234
cc -O2 -fPIC -shared -x c -o "$out/plugin.so" - <<'C'
__thread int counter = 40;
int *counter_address(void) { return &counter; }
C
cc -O2 -x c -o "$out/dltest" - <<'C'
#include <dlfcn.h>
#include <stdio.h>
int main(void)
{
	void *handle = dlopen("./plugin.so", RTLD_NOW);
	if (handle == NULL) {
		puts(dlerror());
		return 1;
	}
	int *(*address)(void) = dlsym(handle, "counter_address");
	int *counter = dlsym(handle, "counter");
	if (address == NULL || counter == NULL || address() != counter)
		return 2;
	if ((*counter)++ != 40 || *address() != 41)
		return 3;
	return dlclose(handle) != 0;
}
C
readelf -Wr "$out/plugin.so" | grep -q R_RISCV_TLS_DTPREL64
