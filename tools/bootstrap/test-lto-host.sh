#!/bin/sh
# Link the process-title calls used by GCC's LTO front end.
set -eu
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
"${CXX:?set CXX to the host C++ compiler}" -Icontrib/gcc-12/include \
    -x c++ - -x none "$1" -o "$tmp/check" <<'CPP'
#include <stdio.h>
#include <stdlib.h>
#include "libiberty.h"

int
main()
{
	setproctitle("lto1-wpa");
	setproctitle("%s", "lto1-ltrans");
	return 0;
}
CPP
"$tmp/check"
