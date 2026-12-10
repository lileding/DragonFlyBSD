#!/bin/sh
set -eu
tools=$1
world=$2
out=$3
export OBJFORMAT_PATH="$tools" PATH="$tools/usr/bin:$PATH"
export CCVER=gcc120 LDVER=ld.bfd BINUTILSVER=binutils234
obj=$world$PWD/usr.bin/truss
cc -nostdinc -isystem "$world/usr/include" -B"$world/usr/lib/" \
    -B"$world/usr/lib/gcc120/" -L"$world/usr/lib" -O2 -fno-builtin \
    -static -o "$out" "$obj/fbsd.o" "$obj/syscalls.o" "$obj/ioctl.o" \
    -Iusr.bin/truss -x c - <<'C'
#include <sys/types.h>
#include <sys/syscall.h>
#include <machine/reg.h>
#include <stdio.h>
#include <unistd.h>
#include <time.h>
#include "truss.h"
#include "extern.h"
char procfs_path[FILENAME_MAX] = ".";
int Procfd;
int
main(void)
{
	struct trussinfo info = { .pid = 1, .outfile = stdout };
	struct reg regs = { 0 };
	FILE *file = fopen("1/regs", "w+x");
	int numbers[] = { SYS_close, SYS_syscall, SYS___syscall };
	if (!file)
		return 1;
	for (int i = 0; i < 3; i++) {
		regs.r_x[8] = numbers[i];
		regs.r_x[0] = i ? SYS_close : 42;
		regs.r_x[1] = 42;
		regs.r_spsr = 0;
		if (pwrite(fileno(file), &regs, sizeof(regs), 0) != sizeof(regs))
			return 2;
		native_syscall_entry(&info, 1);
		regs.r_x[0] = i ? 9 : 0x100000001UL;
		regs.r_spsr = i ? 1U << 29 : 0;
		if (pwrite(fileno(file), &regs, sizeof(regs), 0) != sizeof(regs))
			return 3;
		native_syscall_exit(&info, 0);
	}
	return fclose(file) != 0;
}
C
