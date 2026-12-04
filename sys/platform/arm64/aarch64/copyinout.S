/*-
 * Copyright (c) 2015 The FreeBSD Foundation
 *
 * This software was developed by Andrew Turner under
 * sponsorship from the FreeBSD Foundation.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*
 * Access to user memory from the kernel: copyin/copyout/copyinstr and
 * the fetch/store/atomic word functions, from FreeBSD's copyinout.S and
 * support.S, with DragonFly's interfaces:
 *
 *	fu*()			value, or -1 on a fault
 *	su*()			0, or -1 on a fault
 *	casu32/64()		the value found (the store happened if it
 *				equals the old value), -1 on a fault
 *	swapu32/64()		the previous value, -1 on a fault
 *	fuwordadd32/64()	the previous value, -1 on a fault
 *
 * The user address range is checked against VM_MAX_USER_ADDRESS first.
 * A fault the VM system cannot resolve makes the abort handler resume at
 * the pcb_onfault address set here, with EFAULT in x0.  Single loads and
 * stores use ldtr/sttr, which check user permissions.
 */

#include <machine/asm.h>

#include "assym.h"

/* Set the current thread's fault handler (xzr clears it). */
.macro	set_fault_handler handler, tmp
	ldr	\tmp, [x18, #GD_CURTHREAD]
	ldr	\tmp, [\tmp, #TD_PCB]
	str	\handler, [\tmp, #PCB_ONFAULT]
.endm

/*
 * Branch to bad if [x<user_arg>, x<user_arg> + x<size_arg>) is not all
 * user memory.  Uses x6 and x7.
 */
.macro	check_user_range user_arg, size_arg, bad
	adds	x6, x\user_arg, x\size_arg
	b.cs	\bad
	ldr	x7, =VM_MAX_USER_ADDRESS
	cmp	x6, x7
	b.hi	\bad
.endm

/*
 * Branch to bad unless an access of size bytes at x<user_arg> is in user
 * memory.  Uses x6.
 */
.macro	check_user_access user_arg, size, bad
	ldr	x6, =(VM_MAX_USER_ADDRESS - \size)
	cmp	x\user_arg, x6
	b.hi	\bad
.endm

/*
 * Fault handler for copyin/copyout/copyinstr.
 */
LENTRY(copyio_fault)
	set_fault_handler xzr, x1
copyio_fault_nopcb:
	mov	x0, #EFAULT
	ret
LEND(copyio_fault)

/*
 * int copyout(const void *kaddr, void *udaddr, size_t len)
 */
ENTRY(copyout)
	cbz	x2, 1f
	check_user_range 1, 2, copyio_fault_nopcb
	b	copycommon
1:	mov	x0, xzr
	ret
END(copyout)

/*
 * int copyin(const void *udaddr, void *kaddr, size_t len)
 */
ENTRY(copyin)
	cbz	x2, 1f
	check_user_range 0, 2, copyio_fault_nopcb
	b	copycommon
1:	mov	x0, xzr
	ret
END(copyin)

/*
 * int copyinstr(const void *udaddr, void *kaddr, size_t len, size_t *done)
 *
 * Copies up to len bytes, including the terminating NUL; *done gets the
 * count.  ENAMETOOLONG if no NUL was copied.
 */
ENTRY(copyinstr)
	mov	x5, xzr			/* count = 0 */
	mov	w4, #1			/* nonzero: no NUL seen */
	cbz	x2, 3f

	adr	x6, copyio_fault
	set_fault_handler x6, x7

	ldr	x7, =VM_MAX_USER_ADDRESS
1:	cmp	x0, x7
	b.hs	copyio_fault
	ldtrb	w4, [x0]
	add	x0, x0, #1
	strb	w4, [x1], #1
	add	x5, x5, #1
	cbz	w4, 2f
	sub	x2, x2, #1
	cbnz	x2, 1b

2:	set_fault_handler xzr, x7

3:	cbz	x3, 4f
	str	x5, [x3]

4:	mov	w1, #ENAMETOOLONG
	cmp	w4, #0
	csel	w0, wzr, w1, eq
	ret
END(copyinstr)

/*
 * Copy x2 bytes from x0 to x1 with the copyio fault handler set; jumped
 * to (not called) by copyin and copyout.
 */
	.text
	.align	4
LENTRY(copycommon)
	adr	x6, copyio_fault
	set_fault_handler x6, x7

	/* Check alignment */
	orr	x3, x0, x1
	ands	x3, x3, 0x07
	b.eq	aligned

	/* Unaligned is byte by byte copy */
byte_by_byte:
	ldrb	w3, [x0], #0x01
	strb	w3, [x1], #0x01
	subs	x2, x2, #0x01
	b.ne	byte_by_byte
	b	ending

aligned:
	cmp	x2, #0x10
	b.lt	lead_out
	cmp	x2, #0x40
	b.lt	by_dwords_start

	/* Block copy */
	lsr	x15, x2, #0x06
by_blocks:
	ldp	x3, x4, [x0], #0x10
	ldp	x5, x6, [x0], #0x10
	ldp	x7, x8, [x0], #0x10
	ldp	x9, x10, [x0], #0x10
	stp	x3, x4, [x1], #0x10
	stp	x5, x6, [x1], #0x10
	stp	x7, x8, [x1], #0x10
	stp	x9, x10, [x1], #0x10

	subs	x15, x15, #0x01
	b.ne	by_blocks

	and	x2, x2, #0x3f

by_dwords_start:
	lsr	x15, x2, #0x04
	cbz	x15, lead_out
by_dwords:
	ldp	x3, x4, [x0], #0x10
	stp	x3, x4, [x1], #0x10
	subs	x15, x15, #0x01
	b.ne	by_dwords

	/* Less than 16 bytes to copy */
lead_out:
	tbz	x2, #0x03, last_word
	ldr	x3, [x0], #0x08
	str	x3, [x1], #0x08

last_word:
	tbz	x2, #0x02, last_hword
	ldr	w3, [x0], #0x04
	str	w3, [x1], #0x04

last_hword:
	tbz	x2, #0x01, last_byte
	ldrh	w3, [x0], #0x02
	strh	w3, [x1], #0x02

last_byte:
	tbz	x2, #0x00, ending
	ldrb	w3, [x0]
	strb	w3, [x1]

ending:
	set_fault_handler xzr, x7
	mov	x0, xzr
	ret
LEND(copycommon)

/*
 * Fault handler for the word functions: -1.
 */
LENTRY(fusu_fault)
	set_fault_handler xzr, x1
fusu_fault_nopcb:
	mov	x0, #-1
	ret
LEND(fusu_fault)

/*
 * int fubyte(const uint8_t *base)
 */
ENTRY(fubyte)
	check_user_access 0, 1, fusu_fault_nopcb
	adr	x7, fusu_fault
	set_fault_handler x7, x6
	ldtrb	w0, [x0]
	set_fault_handler xzr, x6
	ret
END(fubyte)

/*
 * int32_t fuword32(const uint32_t *base)
 */
ENTRY(fuword32)
	check_user_access 0, 4, fusu_fault_nopcb
	adr	x7, fusu_fault
	set_fault_handler x7, x6
	ldtr	w0, [x0]
	set_fault_handler xzr, x6
	ret
END(fuword32)

/*
 * int64_t fuword64(const uint64_t *base)
 */
ENTRY(fuword64)
	check_user_access 0, 8, fusu_fault_nopcb
	adr	x7, fusu_fault
	set_fault_handler x7, x6
	ldtr	x0, [x0]
	set_fault_handler xzr, x6
	ret
END(fuword64)

/*
 * int subyte(uint8_t *base, uint8_t byte)
 */
ENTRY(subyte)
	check_user_access 0, 1, fusu_fault_nopcb
	adr	x7, fusu_fault
	set_fault_handler x7, x6
	sttrb	w1, [x0]
	set_fault_handler xzr, x6
	mov	x0, xzr
	ret
END(subyte)

/*
 * int suword32(uint32_t *base, int word)
 */
ENTRY(suword32)
	check_user_access 0, 4, fusu_fault_nopcb
	adr	x7, fusu_fault
	set_fault_handler x7, x6
	sttr	w1, [x0]
	set_fault_handler xzr, x6
	mov	x0, xzr
	ret
END(suword32)

/*
 * int suword64(uint64_t *base, uint64_t word)
 */
ENTRY(suword64)
	check_user_access 0, 8, fusu_fault_nopcb
	adr	x7, fusu_fault
	set_fault_handler x7, x6
	sttr	x1, [x0]
	set_fault_handler xzr, x6
	mov	x0, xzr
	ret
END(suword64)

/*
 * uint32_t casu32(volatile uint32_t *p, uint32_t oldval, uint32_t newval)
 */
ENTRY(casu32)
	check_user_access 0, 4, fusu_fault_nopcb
	adr	x7, fusu_fault
	set_fault_handler x7, x6
1:	ldxr	w3, [x0]
	cmp	w3, w1
	b.ne	2f
	stxr	w4, w2, [x0]
	cbnz	w4, 1b
	b	3f
2:	clrex
3:	set_fault_handler xzr, x6
	mov	w0, w3
	ret
END(casu32)

/*
 * uint64_t casu64(volatile uint64_t *p, uint64_t oldval, uint64_t newval)
 */
ENTRY(casu64)
	check_user_access 0, 8, fusu_fault_nopcb
	adr	x7, fusu_fault
	set_fault_handler x7, x6
1:	ldxr	x3, [x0]
	cmp	x3, x1
	b.ne	2f
	stxr	w4, x2, [x0]
	cbnz	w4, 1b
	b	3f
2:	clrex
3:	set_fault_handler xzr, x6
	mov	x0, x3
	ret
END(casu64)

/*
 * uint32_t swapu32(volatile uint32_t *p, uint32_t val)
 */
ENTRY(swapu32)
	check_user_access 0, 4, fusu_fault_nopcb
	adr	x7, fusu_fault
	set_fault_handler x7, x6
1:	ldxr	w3, [x0]
	stxr	w4, w1, [x0]
	cbnz	w4, 1b
	set_fault_handler xzr, x6
	mov	w0, w3
	ret
END(swapu32)

/*
 * uint64_t swapu64(volatile uint64_t *p, uint64_t val)
 */
ENTRY(swapu64)
	check_user_access 0, 8, fusu_fault_nopcb
	adr	x7, fusu_fault
	set_fault_handler x7, x6
1:	ldxr	x3, [x0]
	stxr	w4, x1, [x0]
	cbnz	w4, 1b
	set_fault_handler xzr, x6
	mov	x0, x3
	ret
END(swapu64)

/*
 * uint32_t fuwordadd32(volatile uint32_t *p, uint32_t val)
 */
ENTRY(fuwordadd32)
	check_user_access 0, 4, fusu_fault_nopcb
	adr	x7, fusu_fault
	set_fault_handler x7, x6
1:	ldxr	w3, [x0]
	add	w5, w3, w1
	stxr	w4, w5, [x0]
	cbnz	w4, 1b
	set_fault_handler xzr, x6
	mov	w0, w3
	ret
END(fuwordadd32)

/*
 * uint64_t fuwordadd64(volatile uint64_t *p, uint64_t val)
 */
ENTRY(fuwordadd64)
	check_user_access 0, 8, fusu_fault_nopcb
	adr	x7, fusu_fault
	set_fault_handler x7, x6
1:	ldxr	x3, [x0]
	add	x5, x3, x1
	stxr	w4, x5, [x0]
	cbnz	w4, 1b
	set_fault_handler xzr, x6
	mov	x0, x3
	ret
END(fuwordadd64)
