#!/bin/sh
# Check the installed tools before target headers and libc exist.
set -eu
make=$1
tools=$("$make" -DNO_ALTCOMPILER TARGET_ARCH=x86_64 -v CTOOLSDEST)
sh tools/bootstrap/tests/test-toolchain-config.sh "$make" "$tools"
host_cc=$("$make" TARGET_ARCH=x86_64 -v HOST_CC)
libdir=$tools$PWD/gnu/usr.bin/cc120/support-libs/libbacktrace
HOST_CC="$host_cc" sh tools/bootstrap/tests/test-backtrace.sh "$libdir/libbacktrace.a"
export PATH="$tools/usr/bin:$PATH" OBJFORMAT_PATH="$tools"
export CCVER=gcc120 LDVER=ld.bfd BINUTILSVER=binutils234
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
test "$("$tools/usr/bin/objformat")" = elf
grep -q '^MACHARCH=x86_64[[:space:]]' "$tools/usr/libexec/custom/cc"
test "$(readlink "$tools/usr/libexec/custom/CC")" = cc
bin=$tools/usr/bin
printf '.text\n.globl entry\nentry: nop\n' | "$bin/as" -o "$tmp/test.o"
"$bin/ld" -r -o "$tmp/linked.o" "$tmp/test.o"
"$bin/readelf" -h "$tmp/linked.o" >"$tmp/header"
grep -q 'Advanced Micro Devices X86-64' "$tmp/header"
test -f "$tools/.cross_done"
"$bin/as" --version >"$tmp/version"
grep -q "GNU Binutils.*2\.34" "$tmp/version"
test "$("$bin/cc" -dumpmachine)" = x86_64-pc-dragonflybsd
plugin=$tools/usr/libexec/binutils234/bfd-plugins/liblto_plugin.so
test -x "$plugin"
if [ "$(uname -s)" = Linux ]; then
	# The linker loads the plugin into the host process.
	readelf -h "$host_cc" | grep Machine >"$tmp/host"
	readelf -h "$plugin" | grep Machine >"$tmp/plugin"
	cmp "$tmp/host" "$tmp/plugin"
fi
cat >"$tmp/start.c" <<'C'
#if !defined(__DragonFly__) || !defined(__x86_64__) || __GNUC__ != 12
#error Wrong cross compiler
#endif
void _start(void) { for (;;) {} }
C
for flag in -fno-lto -flto; do
	"$bin/cc" -O2 "$flag" -ffreestanding -nostdlib -static -Wl,-e,_start \
	    "$tmp/start.c" -o "$tmp/start"
	"$bin/readelf" -h "$tmp/start" >"$tmp/header"
	grep -q 'Advanced Micro Devices X86-64' "$tmp/header"
	grep -q 'EXEC (Executable file)' "$tmp/header"
done
"$bin/c++" -x c++ -c "$tmp/start.c" -o "$tmp/cxx.o"
"$bin/readelf" -h "$tmp/cxx.o" >"$tmp/header"
grep -q 'Advanced Micro Devices X86-64' "$tmp/header"
