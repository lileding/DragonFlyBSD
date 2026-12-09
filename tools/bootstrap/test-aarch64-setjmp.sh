#!/bin/sh
set -eu
tools=$1
world=$2
out=$3
export OBJFORMAT_PATH="$tools" PATH="$tools/usr/bin:$PATH"
export CCVER=gcc120 LDVER=ld.bfd BINUTILSVER=binutils234
cc -nostdinc -isystem "$world/usr/include" -B"$world/usr/lib/" \
    -B"$world/usr/lib/gcc120/" -L"$world/usr/lib" -O2 -static -o "$out" -x c - <<'C'
#include <setjmp.h>
#include <signal.h>

int
main(void)
{
	jmp_buf plain;
	sigjmp_buf saved;
	sigset_t mask, current;

	switch (_setjmp(plain)) {
	case 0: _longjmp(plain, 0);
	case 1: break;
	default: return 1;
	}
	sigemptyset(&mask);
	sigaddset(&mask, SIGUSR1);
	if (sigprocmask(SIG_UNBLOCK, &mask, 0))
		return 2;
	switch (sigsetjmp(saved, 1)) {
	case 0:
		if (sigprocmask(SIG_BLOCK, &mask, 0))
			return 3;
		siglongjmp(saved, 42);
	case 42: break;
	default: return 4;
	}
	if (sigprocmask(SIG_BLOCK, 0, &current) || sigismember(&current, SIGUSR1))
		return 5;
	if (!setjmp(plain))
		longjmp(plain, 1);
	return 0;
}
C
