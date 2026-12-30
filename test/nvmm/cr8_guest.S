/* SPDX-License-Identifier: BSD-2-Clause */
	.section .rodata
	.globl guest, guest_end, irq, gp, bad_write
	.globl outer, inner, after_drop, after_shadow, after_reopen, after_nested
guest:
	movl	$0xfee00000, %ebx
	movl	$0x1ff, 0xf0(%rbx)	/* Enable LAPIC. */
	movl	$0x10000, 0x350(%rbx)	/* Mask unused PIC input. */
	movl	$5, %eax
	movl	$10000, %ecx
1:
	movq	%rax, %cr8
	movq	%cr8, %rax
	cmpl	$5, %eax
	jne	fail
	loop	1b
	movl	0x80(%rbx), %eax
	outb	%al, $0x80
	movl	$0x61, 0x80(%rbx)
	movq	%cr8, %rax
	sti
	nop
	outb	%al, $0x81

	/* Vector 0x41 is pending but masked by CR8=6. */
	outb	%al, $0x82
	movl	$7, %eax
	movq	%rax, %cr8
	movl	$5, %eax
	movq	%rax, %cr8
	decl	%eax
	movq	%rax, %cr8		/* Equal priority still blocks. */
	decl	%eax
	movq	%rax, %cr8
after_drop:
	outb	%al, $0x84

	/* Drop CR8 with IF clear. STI also protects the following NOP. */
	cli
	movl	$6, %eax
	movq	%rax, %cr8
	outb	%al, $0x87
	xorl	%eax, %eax
	movq	%rax, %cr8
	sti
	nop
after_shadow:
	outb	%al, $0x88

	/* IF reopens while the pending class is now masked by CR8. */
	cli
	outb	%al, $0x8f
	movl	$4, %eax
	movq	%rax, %cr8
	sti
	nop
	outb	%al, $0x90
	decl	%eax
	movq	%rax, %cr8
after_reopen:
	outb	%al, $0x91

	/* Enter vector 0x51, then queue 0x61 and 0x41 in its handler. */
	outb	%al, $0x89
	outb	%al, $0x8e

	/* With notifications enabled, only the drop to 3 should exit. */
	movl	$7, %eax
	movq	%rax, %cr8
	movq	%cr8, %rax
	movq	%rax, %cr8
	movl	$3, %eax
	movq	%rax, %cr8
	movl	$2, %eax
	movq	%rax, %cr8
	movq	%cr8, %rax
	outb	%al, $0x85

	movl	$16, %eax
bad_write:
	movq	%rax, %cr8
fail:
	outb	%al, $0xff
irq:
	movq	(%rsp), %rax
	outb	%al, $0x83
	jmp	eoi
outer:
	movl	$7, %eax
	movq	%rax, %cr8
	sti
	nop
	outb	%al, $0x8a
	movl	$5, %eax
	movq	%rax, %cr8		/* Only 0x61 can preempt 0x51. */
after_nested:
	xorl	%eax, %eax
	movq	%rax, %cr8		/* ISR still blocks 0x41. */
	outb	%al, $0x8c
	movl	$0, 0xb0(%rbx)
	outb	%al, $0x8d
	iretq
inner:
	movq	(%rsp), %rax
	outb	%al, $0x8b
eoi:
	movl	$0, 0xb0(%rbx)		/* EOI */
	iretq
gp:
	popq	%rax			/* #GP(0) */
	testq	%rax, %rax
	jnz	fail
	popq	%rax			/* Faulting RIP */
	outb	%al, $0x86
guest_end:
