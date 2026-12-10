#!/bin/sh
# GCC 12 Mach-O skips external symbols. Resolve a local callback instead.
set -eu
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
"${HOST_CC:?set HOST_CC to the host GCC}" -Icontrib/gcc-12/libbacktrace \
    -DHAVE_STDINT_H=1 -x c - -x none "$1" -o "$tmp/check" <<'C'
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "backtrace.h"

static void
fail(void *data, const char *message, int code)
{
	fprintf(stderr, "%s (%d)\n", message, code);
	exit(1);
}

static void
symbol(void *data, uintptr_t pc, const char *name, uintptr_t start,
    uintptr_t size)
{
	*(int *)data = name && strcmp(name, "symbol") == 0 && start == pc;
}

int
main(void)
{
	struct backtrace_state *state;
	int found = 0;

	state = backtrace_create_state(NULL, 0, fail, NULL);
	if (!state || !backtrace_syminfo(state, (uintptr_t)symbol, symbol, fail,
	    &found))
		return 1;
	return !found;
}
C
"$tmp/check"
