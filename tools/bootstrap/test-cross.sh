#!/bin/sh
# Check installed stage 3 binutils on a case-sensitive Darwin object volume.
set -eu
: "${MAKEOBJDIRPREFIX:?set the bootstrap object prefix}"
make=$1
stage() {
	"$make" -f Makefile.inc1 TARGET_ARCH=x86_64 -DNO_ALTCOMPILER "$@"
}
tools=$(stage -v CTOOLSDEST)
LDVER=$(stage -v WORLD_LDVER)
export LDVER
case " $(stage -v XMAKE) " in
*" -DNOPIC "*) ;;
*) echo "Darwin cross tools must skip ELF shared libraries" >&2; exit 1 ;;
esac
test "$("$tools/usr/bin/objformat")" = elf
custom=$tools/usr/libexec/custom
test -f "$custom/cc"
test "$(readlink "$custom/CC")" = cc
grep -q '^MACHARCH=x86_64[[:space:]]' "$custom/cc"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
printf '.text\n.globl entry\nentry: nop\n' | "$tools/usr/bin/as" -o "$tmp/test.o"
"$tools/usr/bin/ld" -r -o "$tmp/linked.o" "$tmp/test.o"
"$tools/usr/bin/readelf" -h "$tmp/linked.o" >"$tmp/header"
grep -q 'Advanced Micro Devices X86-64' "$tmp/header"

# Both GCC and libcpp must use Darwin's available stdio interfaces.
for config in cc_prep/auto-host.h support-libs/libcpp/config.h; do
	"${CXX:?set CXX to the host C++ compiler}" -x c++ -fsyntax-only \
	    -include "gnu/usr.bin/cc120/$config" - <<'CPP'
#if defined(HAVE_FFLUSH_UNLOCKED) || defined(HAVE_FPUTC_UNLOCKED) || \
    defined(HAVE_FPUTS_UNLOCKED) || defined(HAVE_FREAD_UNLOCKED) || \
    defined(HAVE_FWRITE_UNLOCKED) || HAVE_DECL_FFLUSH_UNLOCKED || \
    HAVE_DECL_FPUTC_UNLOCKED || HAVE_DECL_FPUTS_UNLOCKED || \
    HAVE_DECL_FREAD_UNLOCKED || HAVE_DECL_FWRITE_UNLOCKED
#error Unavailable Darwin stdio interface enabled
#endif
#if !HAVE_PUTC_UNLOCKED || !HAVE_GETC_UNLOCKED
#error Available Darwin stdio interface disabled
#endif
CPP
done

"$CXX" -x c++ -fsyntax-only -include gnu/usr.bin/cc120/cc_prep/auto-host.h - <<'CPP'
#ifdef HAVE_POSIX_FALLOCATE
#error Darwin must use ftruncate for GCC modules
#endif
CPP
