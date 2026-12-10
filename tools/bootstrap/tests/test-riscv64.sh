#!/bin/sh
# Assemble and link a standalone program for the DragonFly RISC-V syscall ABI.
set -eu
bin=$1
out=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
version=$(awk '/^#define[[:space:]]+__DragonFly_version/ {print $3}' sys/sys/param.h)
"$bin/as" -o "$tmp/start.o" <<ASM
.section .note.tag,"a",@note
.balign 4
.long 10, 4, 1
.asciz "DragonFly"
.balign 4
.long $version
.section .rodata
message: .ascii "DragonFly RV64 OK\n"
.set length, . - message
.text
.global _start
_start:
	li a0, 1
	lla a1, message
	li a2, length
	li t0, 4
	ecall
	addi a0, a0, -length
	snez a0, a0
	or a0, a0, t0
	li t0, 1
	ecall
ASM
"$bin/ld.bfd" -static -o "$out" "$tmp/start.o"
"$bin/readelf" -h "$out" | grep -Eq 'Machine: +RISC-V'
"$bin/readelf" -h "$out" | grep -q 'double-float ABI'
"$bin/readelf" -n "$out" | grep -q DragonFly
"$bin/objdump" -d "$out" | grep -q 'ecall'
"$bin/readelf" -Wl "$out" | awk '$1 == "LOAD" && !seen++ { mapped = ($2 == "0x000000") } END { exit !mapped }'
