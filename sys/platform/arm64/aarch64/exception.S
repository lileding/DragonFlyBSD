/*-
 * Copyright (c) 2014 Andrew Turner
 * All rights reserved.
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
 * Exception vectors and the trap frame save/restore code for arm64.
 * Derived from FreeBSD's sys/arm64/arm64/exception.S.
 *
 * In the kernel x18 holds the per-cpu globaldata pointer (the kernel is
 * built with -ffixed-x18) and TPIDR_EL1 holds a copy of it.  Coming from
 * EL0, x18 holds whatever user code left there: it is saved in the frame
 * and reloaded from TPIDR_EL1.  Coming from EL1 it is valid already.
 */

#include <machine/asm.h>
#include <machine/armreg.h>

#include "assym.h"

	.text

/*
 * The head of the register save, placed in the vector slot itself, which
 * is 32 instructions long: at most 28 here, one for the branch, three for
 * the guard after it.
 *
 * From EL1 the frame goes 128 bytes below the interrupted stack pointer,
 * as on FreeBSD.  x18 serves as scratch for the old stack pointer and is
 * then reloaded: from the frame (EL1) or from TPIDR_EL1 (EL0).
 */
.macro	save_registers_head el
.if \el == 1
	stp	x0,  x1,  [sp, #-(TF_SIZE - TF_X + 128)]!
.else
	stp	x0,  x1,  [sp, #-(TF_SIZE - TF_X)]!
.endif
	stp	x2,  x3,  [sp, #(2  * 8)]
	stp	x4,  x5,  [sp, #(4  * 8)]
	stp	x6,  x7,  [sp, #(6  * 8)]
	stp	x8,  x9,  [sp, #(8  * 8)]
	stp	x10, x11, [sp, #(10 * 8)]
	stp	x12, x13, [sp, #(12 * 8)]
	stp	x14, x15, [sp, #(14 * 8)]
	stp	x16, x17, [sp, #(16 * 8)]
	stp	x18, x19, [sp, #(18 * 8)]
	stp	x20, x21, [sp, #(20 * 8)]
	stp	x22, x23, [sp, #(22 * 8)]
	stp	x24, x25, [sp, #(24 * 8)]
	stp	x26, x27, [sp, #(26 * 8)]
	stp	x28, x29, [sp, #(28 * 8)]
.if \el == 1
	add	x18, sp, #(TF_SIZE - TF_X + 128)
.else
	mrs	x18, sp_el0
.endif
	mrs	x10, elr_el1
	mrs	x11, spsr_el1
	mrs	x12, esr_el1
	mrs	x13, far_el1
	stp	x18,  lr, [sp, #(TF_SP - TF_X)]!
	stp	x10, x11, [sp, #(TF_ELR)]
	stp	x12, x13, [sp, #(TF_ESR)]
.if \el == 1
	ldr	x18, [sp, #(TF_X + 18 * 8)]
.else
	mrs	x18, tpidr_el1
.endif
.endm

/*
 * The rest of the entry work, in the handler.  From EL0 the frame
 * pointer chain ends here; from EL1 x29 still links to the interrupted
 * code, which keeps it in backtraces.
 */
.macro	save_registers el
.if \el == 0
	mov	x29, #0
.endif
	/* Unmask SError */
	msr	daifclr, #(DAIF_A)
.endm

.macro	restore_registers el
	/*
	 * Mask all exceptions: the frame is about to be torn down, and a
	 * thread may have migrated, so x18 is reloaded last.
	 */
	msr	daifset, #(DAIF_ALL)
.if \el == 0
	ldp	x18,  lr, [sp, #(TF_SP)]
	ldp	x10, x11, [sp, #(TF_ELR)]
	msr	sp_el0, x18
.else
	ldr	lr, [sp, #(TF_LR)]
	ldp	x10, x11, [sp, #(TF_ELR)]
.endif
	msr	spsr_el1, x11
	msr	elr_el1, x10
	ldp	x0,  x1,  [sp, #(TF_X + 0  * 8)]
	ldp	x2,  x3,  [sp, #(TF_X + 2  * 8)]
	ldp	x4,  x5,  [sp, #(TF_X + 4  * 8)]
	ldp	x6,  x7,  [sp, #(TF_X + 6  * 8)]
	ldp	x8,  x9,  [sp, #(TF_X + 8  * 8)]
	ldp	x10, x11, [sp, #(TF_X + 10 * 8)]
	ldp	x12, x13, [sp, #(TF_X + 12 * 8)]
	ldp	x14, x15, [sp, #(TF_X + 14 * 8)]
	ldp	x16, x17, [sp, #(TF_X + 16 * 8)]
.if \el == 0
	/*
	 * Restore the callee saved registers too when returning to user
	 * mode: a system call or signal may have changed them.
	 */
	ldp	x18, x19, [sp, #(TF_X + 18 * 8)]
	ldp	x20, x21, [sp, #(TF_X + 20 * 8)]
	ldp	x22, x23, [sp, #(TF_X + 22 * 8)]
	ldp	x24, x25, [sp, #(TF_X + 24 * 8)]
	ldp	x26, x27, [sp, #(TF_X + 26 * 8)]
	ldp	x28, x29, [sp, #(TF_X + 28 * 8)]
	add	sp, sp, #(TF_SIZE)
.else
	ldr	x29, [sp, #(TF_X + 29 * 8)]
	add	sp, sp, #(TF_SIZE + 128)
	mrs	x18, tpidr_el1
.endif
.endm

ENTRY(handle_el1h_sync)
	save_registers 1
	ldr	x0, [x18, #GD_CURTHREAD]
	mov	x1, sp
	bl	do_el1h_sync
	restore_registers 1
	eret
END(handle_el1h_sync)

ENTRY(handle_el1h_irq)
	save_registers 1
	mov	x0, sp
	bl	arm64_irq_handler
	restore_registers 1
	eret
END(handle_el1h_irq)

ENTRY(handle_el1h_serror)
	save_registers 1
	mov	x0, sp
1:	bl	do_serror
	b	1b
END(handle_el1h_serror)

ENTRY(handle_el0_sync)
	save_registers 0
	ldr	x0, [x18, #GD_CURTHREAD]
	mov	x1, sp
	bl	do_el0_sync
	b	return_to_user
END(handle_el0_sync)

ENTRY(handle_el0_irq)
	save_registers 0
	mov	x0, sp
	bl	arm64_irq_handler
	b	return_to_user
END(handle_el0_irq)

/*
 * Return to EL0 through the trap frame at sp.  Pending ASTs (reschedule,
 * signals, profiling) are handled first: the flags are tested with
 * interrupts masked, so none can be posted unseen between the test and
 * the eret.
 */
LENTRY(return_to_user)
1:
	msr	daifset, #(DAIF_INTR)
	ldr	w1, [x18, #GD_REQFLAGS]
	ldr	w2, =RQF_AST_MASK
	tst	w1, w2
	b.eq	2f
	msr	daifclr, #(DAIF_INTR)
	mov	x0, sp
	bl	arm64_ast
	b	1b
2:
	restore_registers 0
	eret
LEND(return_to_user)

/*
 * fork_trampoline()
 *
 *	Where a new lwp starts: cpu_fork() makes cpu_heavy_restore return
 *	here, with the lwp's trap frame at the top of its kernel stack.  As
 *	for any thread being switched in, the old thread has to be handed
 *	to lwkt_switch_return() and the critical section the switch was
 *	made in has to be left.  Then func(arg, frame) runs: fork_return(),
 *	or the handler set by cpu_set_fork_handler(), e.g. start_init().
 *	When it returns, the thread goes to user mode through the frame.
 *
 *	Entry: x0 = old thread, x19 = func, x20 = arg, sp = trap frame.
 */
ENTRY(fork_trampoline)
	mov	x29, #0
	bl	lwkt_switch_return
	ldr	x1, [x18, #GD_CURTHREAD]
	ldr	w2, [x1, #TD_CRITCOUNT]
	sub	w2, w2, #1
	str	w2, [x1, #TD_CRITCOUNT]

	mov	x0, x20
	mov	x1, sp
	blr	x19
	b	return_to_user
END(fork_trampoline)

ENTRY(handle_el0_serror)
	save_registers 0
	mov	x0, sp
1:	bl	do_serror
	b	1b
END(handle_el0_serror)

/* EL1t vectors, FIQs and AArch32: none of these are used */
ENTRY(handle_empty_exception)
	save_registers 0
	mov	x0, sp
1:	bl	unhandled_exception
	b	1b
END(handle_empty_exception)

.macro	vector	name, el
	.align 7
	save_registers_head \el
	b	handle_\name
	dsb	sy
	isb
	/* Break instruction to ensure we aren't executing code here. */
	brk	0x42
.endm

.macro	vempty el
	vector	empty_exception \el
.endm

	.align 11
	.globl exception_vectors
exception_vectors:
	vempty 1		/* Synchronous EL1t */
	vempty 1		/* IRQ EL1t */
	vempty 1		/* FIQ EL1t */
	vempty 1		/* Error EL1t */

	vector el1h_sync 1	/* Synchronous EL1h */
	vector el1h_irq 1	/* IRQ EL1h */
	vempty 1		/* FIQ EL1h */
	vector el1h_serror 1	/* Error EL1h */

	vector el0_sync 0	/* Synchronous 64-bit EL0 */
	vector el0_irq 0	/* IRQ 64-bit EL0 */
	vempty 0		/* FIQ 64-bit EL0 */
	vector el0_serror 0	/* Error 64-bit EL0 */

	vempty 0		/* Synchronous 32-bit EL0 */
	vempty 0		/* IRQ 32-bit EL0 */
	vempty 0		/* FIQ 32-bit EL0 */
	vempty 0		/* Error 32-bit EL0 */
