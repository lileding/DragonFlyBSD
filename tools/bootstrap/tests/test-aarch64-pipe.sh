#!/bin/sh
set -eu
tools=$1
world=$2
out=$3
export OBJFORMAT_PATH="$tools" PATH="$tools/usr/bin:$PATH"
export CCVER=gcc120 LDVER=ld.bfd BINUTILSVER=binutils234
cc -nostdinc -isystem "$world/usr/include" -B"$world/usr/lib/" \
    -B"$world/usr/lib/gcc120/" -L"$world/usr/lib" -O2 -static -o "$out" -x c - <<'C'
#include <fcntl.h>
#include <unistd.h>

static int
check(int fd[2])
{
	char c;

	if (write(fd[1], "X", 1) != 1 || read(fd[0], &c, 1) != 1 || c != 'X')
		return 1;
	return close(fd[0]) || close(fd[1]);
}

int
main(void)
{
	int fd[2] = { -1, -1 };

	if (pipe(fd) || check(fd))
		return 1;
	if (pipe2(fd, O_CLOEXEC))
		return 2;
	if (fcntl(fd[0], F_GETFD) != FD_CLOEXEC ||
	    fcntl(fd[1], F_GETFD) != FD_CLOEXEC)
		return 3;
	return check(fd);
}
C
