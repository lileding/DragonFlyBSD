#!/bin/sh
# Build a freestanding DragonFly executable without target libc or crt objects.
set -eu
tools=$1
out=$2
cc=$tools/usr/bin/cc
export OBJFORMAT_PATH="$tools" PATH="$tools/usr/bin:$PATH" CCVER=gcc120 LDVER=ld.bfd BINUTILSVER=binutils234
test "$("$cc" -dumpmachine)" = aarch64-pc-dragonflybsd
version=$(awk '/^#define[[:space:]]+__DragonFly_version/ {print $3}' sys/sys/param.h)
"$cc" -O2 -ffreestanding -nostdlib -static -fno-stack-protector \
    -DVERSION="$version" -x c -o "$out" - <<'C'
#if !defined(__aarch64__) || !defined(__DragonFly__) || !defined(__LP64__) || __GNUC__ != 12
#error Wrong target
#endif
static const struct {
	unsigned namesz, descsz, type;
	char name[12];
	unsigned version;
} note __attribute__((used, section(".note.tag"), aligned(4))) =
    { 10, 4, 1, "DragonFly", VERSION };

void
_start(void)
{
	static const char message[] = "DragonFly arm64 C OK\n";
	register long result asm("x0") = 1;
	register const char *data asm("x1") = message;
	register long size asm("x2") = sizeof(message) - 1;
	register long number asm("x8") = 4;

	asm volatile("svc #0" : "+r"(result) : "r"(data), "r"(size),
	    "r"(number) : "cc", "memory");
	result = result != sizeof(message) - 1;
	number = 1;
	asm volatile("svc #0" : : "r"(result), "r"(number) : "memory");
	__builtin_unreachable();
}
C
"$tools/usr/bin/readelf" -h "$out" | grep -Eq 'Machine: +AArch64'
"$tools/usr/bin/readelf" -n "$out" | grep -q DragonFly
