#!/bin/sh
set -eu
tools=$1
world=$2
export OBJFORMAT_PATH="$tools" PATH="$tools/usr/bin:$PATH"
export CCVER=gcc120 LDVER=ld.bfd BINUTILSVER=binutils234
cc -nostdinc -isystem "$world/usr/include" -Werror -fsyntax-only -x c - <<'C'
#include <sys/param.h>
#include <sys/stat.h>
#include <stdint.h>
#include <float.h>
_Static_assert(LDBL_MANT_DIG == 113, "expected binary128 long double");
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <signal.h>
#include <wchar.h>
_Static_assert(WCHAR_MAX == __WCHAR_MAX__, "wrong wchar_t limits");
_Static_assert(UINT64_C(1) << 63 == 0x8000000000000000UL, "wrong constant width");
#include <machine/elf.h>
_Static_assert(sizeof(uintptr_t) == 8, "expected LP64");
_Static_assert(sizeof(long) == 8, "expected 64-bit long");
_Static_assert(ELF_TARG_MACH == EM_AARCH64, "wrong ELF machine");
C
