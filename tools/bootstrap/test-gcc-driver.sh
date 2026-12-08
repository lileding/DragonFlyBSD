#!/bin/sh
# Only x86 hosts can probe their local CPU for -march=native.
set -eu
make=$1
for host in aarch64 x86_64 i386; do
	for driver in cc c++ cpp; do
		sources=$("$make" -C "gnu/usr.bin/cc120/drivers/$driver" \
		    -DBOOTSTRAPPING MACHINE_ARCH="$host" TARGET_ARCH=x86_64 -v SRCS)
		case "$host: $sources " in
		aarch64:*" driver-i386.cc "*) exit 1 ;;
		aarch64:*" gcc.cc "*) ;;
		*:*" driver-i386.cc "*) ;;
		*) echo "Unexpected $driver sources on $host: $sources" >&2; exit 1 ;;
		esac
	done
done
