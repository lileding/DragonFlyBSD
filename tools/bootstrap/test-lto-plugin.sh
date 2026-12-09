#!/bin/sh
# Exercise the installed cross compiler before target headers or libc exist.
set -eu
tools=$1
out=$2
export PATH="$tools/usr/bin:$PATH" OBJFORMAT_PATH="$tools"
export CCVER=gcc120 LDVER=ld.bfd BINUTILSVER=binutils234
mkdir -p "$out"
cat >"$out/hello.c" <<'C'
#if !defined(__DragonFly__) || !defined(__x86_64__)
#error Wrong target
#endif
void
_start(void)
{
	static const char message[] = "DragonFly cross GCC 12 OK\n";
	long written;

	/* DragonFly x86-64 write(1, message, length) and exit(status). */
	__asm__ volatile("syscall" : "=a"(written) : "0"(4L), "D"(1L),
	    "S"(message), "d"(sizeof(message) - 1) : "rcx", "r11", "memory");
	__asm__ volatile("syscall" : : "a"(1L),
	    "D"(written == sizeof(message) - 1 ? 37L : 1L)
	    : "rcx", "r11", "memory");
	__builtin_unreachable();
}
C
build() {
	name=$1
	shift
	"$tools/usr/bin/cc" -O2 -ffreestanding -nostdlib -static -Wl,-e,_start \
	    "$@" "$out/hello.c" -o "$out/$name"
	"$tools/usr/bin/readelf" -h "$out/$name" >"$out/$name.header"
	grep -q 'Advanced Micro Devices X86-64' "$out/$name.header"
}
build hello
build hello-lto -flto
test -x "$tools/usr/libexec/binutils234/bfd-plugins/liblto_plugin.so"
