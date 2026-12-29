/* SPDX-License-Identifier: BSD-2-Clause */
	.section .rodata
	.code16
	.globl guest, guest_end
guest:
	outb	%al, $0x80		/* SIPI vector 0 also starts here. */
	jmp	start
	.org	4 * 0x41
	.word	ipi - guest, 0
	.org	4 * 0x51
	.word	msi - guest, 0
	.org	4 * 0x61
	.word	level - guest, 0
	.org	0x400
start:
	movl	$0xfee00000, %edi
	movl	$0x1ff, 0xf0(%edi)
	movl	$0x10000, 0x350(%edi)
	testw	%dx, %dx
	jnz	ready
	movl	$0xfec00000, %esi
	movl	$0x32, (%esi)		/* IOAPIC pin 17 to BSP. */
	movl	$0x8061, 0x10(%esi)
	movl	$0xcc500, 0x300(%edi)
	movl	$0xc0600, 0x300(%edi)
ready:
	outb	%al, $0x81
	sti
1:
	movw	$32, %cx
2:
	pause
	loop	2b
	movl	$0xc4041, 0x300(%edi)	/* Fixed IPI to the other CPU. */
	cmpb	$0, 0x920
	je	1b
	cli
	outb	%al, $0x82
ipi:
	incl	(%bx)
	jmp	eoi
msi:
	incl	4(%bx)
	jmp	eoi
level:
	incl	8(%bx)
eoi:
	movl	$0, 0xb0(%edi)
	iret
guest_end:
	.code64
