#!/bin/sh
# Assemble and link a standalone DragonFly program for qemu-aarch64-static.
set -eu
bin=$1
out=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
version=$(awk '/^#define[[:space:]]+__DragonFly_version/ {print $3}' sys/sys/param.h)
"$bin/as" -o "$tmp/start.o" <<ASM
.section .note.tag,"a",%note
.balign 4
.long 10, 4, 1
.asciz "DragonFly"
.balign 4
.long $version
.text
.global _start
_start:
	mov x0, #1
	adrp x1, message
	add x1, x1, :lo12:message
	mov x2, #length
	mov x8, #4
	svc #0
	cmp x0, #length
	cset x0, ne
	mov x8, #1
	svc #0
.section .rodata
message: .ascii "DragonFly aarch64 OK\n"
.set length, . - message
ASM
"$bin/ld.bfd" -static -o "$out" "$tmp/start.o"
"$bin/readelf" -h "$out" | grep -Eq 'Machine: +AArch64'
"$bin/readelf" -n "$out" | grep -q DragonFly
"$bin/objdump" -d "$out" | grep -q 'svc'
# libc reads PT_TLS through AT_PHDR, so the headers must be mapped.
"$bin/readelf" -Wl "$out" | awk '$1 == "LOAD" && !seen++ { mapped = ($2 == "0x000000") } END { exit !mapped }'
