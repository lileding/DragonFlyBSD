#!/bin/sh
# Build a live-query and crash-dump check for the isolated vkernel.
set -eu
tools=$1
world=$2
out=$3
export OBJFORMAT_PATH="$tools" PATH="$tools/usr/bin:$PATH"
export CCVER=gcc120 LDVER=ld.bfd BINUTILSVER=binutils234
mkdir -p "$out"
cc -nostdinc -isystem "$world/usr/include" -B"$world/usr/lib/" \
    -B"$world/usr/lib/gcc120/" -L"$world/usr/lib" -Wall -Werror \
    -Wl,--dynamic-linker=/mnt/dyn/ld-elf.so.2 -o "$out/kvm-test" -x c - -lkvm <<'C'
#include <sys/param.h>
#include <sys/sysctl.h>
#include <fcntl.h>
#include <kvm.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
	char error[_POSIX2_LINE_MAX];
	kvm_t *kd;
	int count;

	if (argc != 1)
		return 1;
	kd = kvm_openfiles(argv[0], argv[0], NULL, O_RDONLY, error);
	if (kd != NULL || strstr(error, "crash dumps are not supported") == NULL)
		return 2;
	kd = kvm_openfiles("/dev/null", "/dev/null", NULL, O_RDONLY, error);
	if (kd == NULL) {
		fprintf(stderr, "%s\n", error);
		return 3;
	}
	if (kvm_getprocs(kd, KERN_PROC_PID, getpid(), &count) == NULL ||
	    count != 1) {
		fprintf(stderr, "%s\n", kvm_geterr(kd));
		return 4;
	}
	return kvm_close(kd) != 0;
}
C
