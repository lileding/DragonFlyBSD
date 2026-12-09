#!/bin/sh
set -eu
tools=$1
world=$2
out=$3
export OBJFORMAT_PATH="$tools" PATH="$tools/usr/bin:$PATH"
export CCVER=gcc120 LDVER=ld.bfd BINUTILSVER=binutils234
c++ -nostdinc -nostdinc++ -isystem "$world/usr/include/c++/12.0" \
    -isystem "$world/usr/include" -B"$world/usr/lib/" \
    -B"$world/usr/lib/gcc120/" -L"$world/usr/lib/gcc120" -L"$world/usr/lib" \
    -std=c++17 -O2 -static -o "$out" -x c++ - <<'CPP'
#include <stdexcept>
#include <string>
#include <vector>

static std::vector<std::string> names = { "DragonFly", "aarch64" };

int
main()
{
	if (names.at(1) != "aarch64")
		return 1;
	try {
		names.at(2);
	} catch (const std::out_of_range &error) {
		return *error.what() == 0;
	}
	return 2;
}
CPP
exec sh "$(dirname "$0")/test-aarch64-static.sh" "$tools" "$world$PWD" sbin/devd/devd
