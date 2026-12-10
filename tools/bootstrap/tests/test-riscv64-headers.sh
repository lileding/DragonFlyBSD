#!/bin/sh
set -eu
tools=$1
world=$2
export OBJFORMAT_PATH="$tools" PATH="$tools/usr/bin:$PATH"
export CCVER=gcc120 LDVER=ld.bfd BINUTILSVER=binutils234
cc -nostdinc -isystem "$world/usr/include" -Werror -fsyntax-only -x c - <<'C'
#include <cpu/param.h>
_Static_assert(DEV_BSIZE == 512, "wrong disk block size");
#include <sys/param.h>
#include <machine/cpu.h>
_Static_assert(CPU_ADJKERNTZ == 2 && CPU_DISRTCSET == 3 && CPU_WALLCLOCK == 5, "RTC sysctl IDs");
_Static_assert(sizeof(off_t) == 8, "expected 64-bit file offsets");
#include <sys/stat.h>
#include <sys/disklabel32.h>
#include <sched.h>
_Static_assert(LABELSECTOR32 == 1 && LABELOFFSET32 == 0, "disklabel layout");
_Static_assert(btodb(1ULL << 39) == (1ULL << 30), "block conversion");
_Static_assert(dbtob(1U << 23) == (1ULL << 32), "byte conversion");
int count(cpu_set_t *set) { return CPU_COUNT(set); }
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
_Static_assert(ELF_TARG_MACH == EM_RISCV, "wrong ELF machine");
#include <sys/ucontext.h>
#include <stddef.h>
_Static_assert(sizeof(mcontext_t) == 864, "QEMU signal context ABI");
_Static_assert(sizeof(ucontext_t) == 944, "DragonFly ucontext ABI");
_Static_assert(offsetof(mcontext_t, mc_fpregs) == 264, "register layout");
C
