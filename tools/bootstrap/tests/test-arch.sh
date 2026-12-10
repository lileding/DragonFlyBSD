#!/bin/sh
# Backend selection must follow the target even on a host with the same CPU.
set -eu
make=$1
test "$("$make" TARGET_ARCH=aarch64 -v TARGET_PLATFORM)" = arm64
test "$("$make" TARGET_ARCH=x86_64 -v TARGET_PLATFORM)" = pc64
for arch in aarch64 x86_64; do
	dir=gnu/usr.bin/binutils234/block2/gas
	test "$("$make" -C "$dir" TARGET_ARCH=$arch -v TARGET_ALIAS)" = "$arch-pc-dragonfly"
	flags=$("$make" -C "$dir" TARGET_ARCH=$arch CCVER=gcc120 -v FLAGS.write.o)
	case " $flags " in
	*" -Wno-error=dangling-pointer "*) test "$arch" = aarch64 ;;
	*) test "$arch" = x86_64 ;;
	esac
	dir=gnu/usr.bin/cc120/libbackend
	files=$("$make" -C "$dir" -DDFLY_CTOOLS TARGET_ARCH=$arch -v warn_FLAGS_FILES)
	case " $files " in
	*" aarch64.cc "*) test "$arch" = aarch64 ;;
	*) test "$arch" = x86_64 ;;
	esac
done

tools=$("$make" -DNO_ALTCOMPILER TARGET_ARCH=aarch64 -v CTOOLSDEST)
test -f "$tools/.cross_done"
grep -q '^MACHARCH=aarch64[[:space:]]' "$tools/usr/libexec/custom/cc"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
bin=$tools/usr/bin
export OBJFORMAT_PATH="$tools" PATH="$bin:$PATH"
export CCVER=gcc120 LDVER=ld.bfd BINUTILSVER=binutils234
sh tools/bootstrap/tests/test-aarch64.sh "$bin" "$tmp/asm"
sh tools/bootstrap/tests/test-aarch64-gcc.sh "$tools" "$tmp/hello"
echo 'extern "C" void _start(void) { for (;;) {} }' |
    "$bin/c++" -ffreestanding -fno-stack-protector -nostdlib -static -flto \
    -x c++ -o "$tmp/cxx" -
"$bin/readelf" -h "$tmp/cxx" | grep -Eq 'Machine: +AArch64'
