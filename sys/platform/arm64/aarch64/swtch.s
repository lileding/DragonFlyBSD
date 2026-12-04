/*-
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 *
 * This code is part of the DragonFly arm64 port and implements the
 * LWKT (Light Weight Kernel Thread) context switching mechanism for
 * the ARM64 architecture.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 * 3. Neither the name of The DragonFly Project nor the names of its
 *    contributors may be used to endorse or promote products derived
 *    from this software without specific, prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE
 * COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT
 * OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include "assym.h"

/*
 * ARM64 ABI Notes:
 *   - x0-x7:   argument/result registers (caller-saved)
 *   - x8:      indirect result location register (caller-saved)
 *   - x9-x15:  temporary registers (caller-saved)
 *   - x16-x17: intra-procedure-call scratch registers (caller-saved)
 *   - x18:     platform register - reserved for per-CPU globaldata pointer
 *   - x19-x28: callee-saved registers
 *   - x29:     frame pointer (fp) - callee-saved
 *   - x30:     link register (lr) - holds return address
 *   - sp:      stack pointer
 *
 * DragonFly LWKT Switch Model:
 *   - td_sp in thread struct holds the saved stack pointer
 *   - Push restore function address onto stack before switching
 *   - ret instruction pops restore function and jumps to it
 *   - Switch function returns old thread pointer for lwkt_switch_return()
 */

/* Alias for link register */
#define	lr	x30

/*
 * Macro to define a function entry point
 */
#define ENTRY(sym)	\
	.text;		\
	.globl sym;	\
	.align 2;	\
	.type sym, @function; \
sym:

#define END(sym)	\
	.size sym, . - sym

/*
 * cpu_lwkt_switch(struct thread *ntd)
 *
 *	Standard LWKT switching function.  Only callee-saved registers are
 *	saved and we don't bother with the MMU state or anything else.
 *
 *	This function is always called while in a critical section.
 *
 *	x0 = new thread to switch to
 *	x18 = per-CPU globaldata pointer (preserved, never saved/restored)
 *
 *	Returns the old thread pointer in x0 for lwkt_switch_return().
 */
ENTRY(cpu_lwkt_switch)
	/*
	 * Get the current thread from globaldata.
	 * x1 = oldtd (current thread, becomes old after switch)
	 */
	ldr	x1, [x18, #GD_CURTHREAD]

	/*
	 * Save callee-saved registers on the stack.
	 * We save: x19-x28, x29 (fp), x30 (lr)
	 * Total: 12 registers = 96 bytes
	 * Stack must be 16-byte aligned, 96 is already aligned.
	 */
	sub	sp, sp, #96
	stp	x19, x20, [sp, #0]
	stp	x21, x22, [sp, #16]
	stp	x23, x24, [sp, #32]
	stp	x25, x26, [sp, #48]
	stp	x27, x28, [sp, #64]
	stp	x29, x30, [sp, #80]

	/*
	 * Push the restore function address onto the stack.
	 * ARM64 'ret' returns to lr (x30), not the stack, so we store
	 * the restore address here and load it into lr before returning.
	 * Use adrp/add for full address range support.
	 */
	adrp	x2, cpu_lwkt_restore
	add	x2, x2, :lo12:cpu_lwkt_restore
	sub	sp, sp, #16
	str	x2, [sp]

	/*
	 * Save our stack pointer in the old thread's td_sp.
	 */
	mov	x2, sp
	str	x2, [x1, #TD_SP]

	/*
	 * Switch to the new thread:
	 * 1. Set curthread to new thread
	 * 2. Load new thread's stack pointer
	 * 3. Load restore function address into lr
	 * 4. Return (jumps to address in lr)
	 *
	 * x0 = newtd (preserved from function argument)
	 * x1 = oldtd (to be returned by restore function)
	 */
	str	x0, [x18, #GD_CURTHREAD]	/* curthread = newtd */
	ldr	x2, [x0, #TD_SP]		/* x2 = newtd->td_sp */
	mov	sp, x2				/* switch stacks */

	/*
	 * Load restore function address from new thread's stack into lr.
	 * The restore function address was pushed by the previous switch
	 * (or by cpu_set_thread_handler for new threads).
	 */
	ldr	x30, [sp]

	/*
	 * Set up arguments for restore function:
	 * x0 = newtd (new thread, now current)
	 * x1 = oldtd (old thread, for lwkt_switch_return)
	 *
	 * x0 already contains newtd (preserved from function argument)
	 * x1 already contains oldtd (loaded at line 91)
	 */

	/*
	 * Return to the restore function (address now in lr).
	 */
	ret
END(cpu_lwkt_switch)

/*
 * cpu_lwkt_restore()
 *
 *	Standard LWKT restore function.  This function is always called
 *	while in a critical section.
 *
 *	Entry: x0 = new thread (current thread after switch)
 *	       x1 = old thread (to be returned to caller)
 *	       sp points to saved registers on new thread's stack
 *
 *	Returns: x0 = old thread (for lwkt_switch_return)
 */
ENTRY(cpu_lwkt_restore)
	/*
	 * Save oldtd (x1) - we need to return it after restoring registers.
	 * Use x9 (caller-saved temp) since we're about to restore x19-x28.
	 */
	mov	x9, x1

	/*
	 * Pop the restore function address placeholder (already consumed by ret).
	 * The ret that got us here already popped the address, but we pushed
	 * it with sub sp, #16 and only stored 8 bytes. Adjust sp.
	 */
	add	sp, sp, #16

	/*
	 * Restore callee-saved registers.
	 */
	ldp	x19, x20, [sp, #0]
	ldp	x21, x22, [sp, #16]
	ldp	x23, x24, [sp, #32]
	ldp	x25, x26, [sp, #48]
	ldp	x27, x28, [sp, #64]
	ldp	x29, x30, [sp, #80]
	add	sp, sp, #96

	/*
	 * Return to the original caller of cpu_lwkt_switch.
	 * x0 = old thread (for lwkt_switch_return)
	 */
	mov	x0, x9
	ret
END(cpu_lwkt_restore)

/*
 * cpu_idle_restore()
 *
 *	One-time restore function for the idle thread.  This is used to
 *	bootstrap into the cpu_idle() LWKT.  After that, cpu_lwkt_switch()
 *	will be used for switching.
 *
 *	Entry: x0 = new thread (idle thread, already set as curthread)
 *	       x1 = old thread (for lwkt_switch_return on CPU 0)
 *	       x18 = per-CPU globaldata pointer
 *
 *	Note: The idle thread's stack was set up by cpu_gdinit() with
 *	      the restore function address pushed.
 */
ENTRY(cpu_idle_restore)
	/*
	 * Set up a NULL frame pointer for backtraces.
	 */
	mov	x29, #0

	/*
	 * Pop the restore address placeholder from the stack.
	 * (We're already here, so just adjust sp)
	 */
	add	sp, sp, #16

	/*
	 * For non-BSP CPUs, we need to call ap_init() and manually
	 * handle TDF_RUNNING flags since we won't return through
	 * lwkt_switch_return.
	 *
	 * For the BSP (CPU 0), we use normal lwkt_switch_return semantics.
	 */
	ldr	w2, [x18, #GD_CPUID]
	cbnz	w2, 1f

	/*
	 * CPU 0 (BSP): Use normal lwkt_switch_return semantics.
	 * Save the new thread and call lwkt_switch_return with old thread.
	 */
	mov	x19, x0			/* save newtd in callee-saved reg */
	mov	x0, x1			/* arg0 = oldtd */
	bl	lwkt_switch_return
	mov	x0, x19			/* restore newtd for cpu_idle arg */
	b	cpu_idle

1:
	/*
	 * Non-BSP CPU: Clear TDF_RUNNING on old thread, set on new,
	 * then call ap_init().
	 *
	 * x0 = newtd, x1 = oldtd
	 */
	ldr	w2, [x1, #TD_FLAGS]
	and	w2, w2, #(~TDF_RUNNING)
	str	w2, [x1, #TD_FLAGS]

	ldr	w2, [x0, #TD_FLAGS]
	orr	w2, w2, #TDF_RUNNING
	str	w2, [x0, #TD_FLAGS]

	bl	ap_init

	/* Fall through to cpu_idle */
	b	cpu_idle
END(cpu_idle_restore)

/*
 * Save and load the FP/SIMD registers (struct pcb_fpu at \base).
 * \tmp is a scratch general register.
 */
.macro	fpu_save_regs base, tmp
	stp	q0,  q1,  [\base, #(0  * 16)]
	stp	q2,  q3,  [\base, #(2  * 16)]
	stp	q4,  q5,  [\base, #(4  * 16)]
	stp	q6,  q7,  [\base, #(6  * 16)]
	stp	q8,  q9,  [\base, #(8  * 16)]
	stp	q10, q11, [\base, #(10 * 16)]
	stp	q12, q13, [\base, #(12 * 16)]
	stp	q14, q15, [\base, #(14 * 16)]
	stp	q16, q17, [\base, #(16 * 16)]
	stp	q18, q19, [\base, #(18 * 16)]
	stp	q20, q21, [\base, #(20 * 16)]
	stp	q22, q23, [\base, #(22 * 16)]
	stp	q24, q25, [\base, #(24 * 16)]
	stp	q26, q27, [\base, #(26 * 16)]
	stp	q28, q29, [\base, #(28 * 16)]
	stp	q30, q31, [\base, #(30 * 16)]
	mrs	x\tmp, fpcr
	str	w\tmp, [\base, #FPU_FPCR]
	mrs	x\tmp, fpsr
	str	w\tmp, [\base, #FPU_FPSR]
.endm

.macro	fpu_load_regs base, tmp
	ldp	q0,  q1,  [\base, #(0  * 16)]
	ldp	q2,  q3,  [\base, #(2  * 16)]
	ldp	q4,  q5,  [\base, #(4  * 16)]
	ldp	q6,  q7,  [\base, #(6  * 16)]
	ldp	q8,  q9,  [\base, #(8  * 16)]
	ldp	q10, q11, [\base, #(10 * 16)]
	ldp	q12, q13, [\base, #(12 * 16)]
	ldp	q14, q15, [\base, #(14 * 16)]
	ldp	q16, q17, [\base, #(16 * 16)]
	ldp	q18, q19, [\base, #(18 * 16)]
	ldp	q20, q21, [\base, #(20 * 16)]
	ldp	q22, q23, [\base, #(22 * 16)]
	ldp	q24, q25, [\base, #(24 * 16)]
	ldp	q26, q27, [\base, #(26 * 16)]
	ldp	q28, q29, [\base, #(28 * 16)]
	ldp	q30, q31, [\base, #(30 * 16)]
	ldr	w\tmp, [\base, #FPU_FPCR]
	msr	fpcr, x\tmp
	ldr	w\tmp, [\base, #FPU_FPSR]
	msr	fpsr, x\tmp
.endm

/*
 * void fpu_save(struct pcb_fpu *)
 * void fpu_restore(struct pcb_fpu *)
 *
 *	Save the current FP/SIMD registers to, or load them from, a save
 *	area: for fork, signal frames and sigreturn.
 */
ENTRY(fpu_save)
	fpu_save_regs x0, 1
	ret
END(fpu_save)

ENTRY(fpu_restore)
	fpu_load_regs x0, 1
	ret
END(fpu_restore)

/*
 * void fpu_zero(void)
 *
 *	Clear the FP/SIMD registers, FPCR and FPSR (exec).
 */
ENTRY(fpu_zero)
	movi	v0.2d, #0
	movi	v1.2d, #0
	movi	v2.2d, #0
	movi	v3.2d, #0
	movi	v4.2d, #0
	movi	v5.2d, #0
	movi	v6.2d, #0
	movi	v7.2d, #0
	movi	v8.2d, #0
	movi	v9.2d, #0
	movi	v10.2d, #0
	movi	v11.2d, #0
	movi	v12.2d, #0
	movi	v13.2d, #0
	movi	v14.2d, #0
	movi	v15.2d, #0
	movi	v16.2d, #0
	movi	v17.2d, #0
	movi	v18.2d, #0
	movi	v19.2d, #0
	movi	v20.2d, #0
	movi	v21.2d, #0
	movi	v22.2d, #0
	movi	v23.2d, #0
	movi	v24.2d, #0
	movi	v25.2d, #0
	movi	v26.2d, #0
	movi	v27.2d, #0
	movi	v28.2d, #0
	movi	v29.2d, #0
	movi	v30.2d, #0
	movi	v31.2d, #0
	msr	fpcr, xzr
	msr	fpsr, xzr
	ret
END(fpu_zero)

/*
 * cpu_heavy_switch(struct thread *ntd)
 *
 *	Switch away from a heavy weight thread (one with a user context).
 *	The callee-saved registers, sp, the return address, the user TLS
 *	register and the FP/SIMD registers go to the pcb, and
 *	cpu_heavy_restore is pushed as the
 *	LWKT restore function, so whatever thread runs next can switch
 *	back to us with a plain td_sp/ret.
 *
 *	Entry: x0 = new thread, x18 = globaldata.  Called in a critical
 *	section; the restore function gets x0 = new and x1 = old thread.
 */
ENTRY(cpu_heavy_switch)
	ldr	x1, [x18, #GD_CURTHREAD]	/* x1 = old thread */
	ldr	x2, [x1, #TD_PCB]
	stp	x19, x20, [x2, #PCB_X19]
	stp	x21, x22, [x2, #PCB_X21]
	stp	x23, x24, [x2, #PCB_X23]
	stp	x25, x26, [x2, #PCB_X25]
	stp	x27, x28, [x2, #PCB_X27]
	str	x29, [x2, #PCB_X29]
	str	x30, [x2, #PCB_LR]
	mov	x3, sp
	str	x3, [x2, #PCB_SP]
	mrs	x3, tpidr_el0
	str	x3, [x2, #PCB_TPIDR_EL0]
	add	x4, x2, #PCB_FPU
	fpu_save_regs x4, 3

	/* Push the LWKT restore function and save td_sp */
	adrp	x3, cpu_heavy_restore
	add	x3, x3, :lo12:cpu_heavy_restore
	sub	sp, sp, #16
	str	x3, [sp]
	mov	x3, sp
	str	x3, [x1, #TD_SP]

	/* curthread = new thread, switch stacks, ret into its restore */
	str	x0, [x18, #GD_CURTHREAD]
	ldr	x3, [x0, #TD_SP]
	mov	sp, x3
	ldr	x30, [sp]
	ret
END(cpu_heavy_switch)

/*
 * cpu_heavy_restore()
 *
 *	LWKT restore function of a heavy weight thread.  Loads the
 *	thread's address space (TTBR0), user TLS register and FP/SIMD
 *	registers, then the registers saved in its pcb, and returns to
 *	pcb_lr with the old
 *	thread in x0: into lwkt_switch(), or into fork_trampoline for a
 *	new lwp (cpu_fork()).
 *
 *	Entry: x0 = new thread (curthread), x1 = old thread,
 *	       sp = new thread's td_sp (the restore function slot).
 */
ENTRY(cpu_heavy_restore)
	add	sp, sp, #16			/* drop the restore slot */
	ldr	x2, [x0, #TD_PCB]

	/*
	 * Load the address space.  No ASIDs yet: the TLB entries of the
	 * previous TTBR0 have to go.
	 */
	ldr	x3, [x2, #PCB_TTBR0]
	cbnz	x3, 1f
	adrp	x3, arm64_kernel_ttbr0
	ldr	x3, [x3, :lo12:arm64_kernel_ttbr0]
1:
	mrs	x4, ttbr0_el1
	cmp	x3, x4
	b.eq	2f
	msr	ttbr0_el1, x3
	isb
	dsb	ishst
	tlbi	vmalle1
	dsb	nsh
	isb
2:
	ldr	x3, [x2, #PCB_TPIDR_EL0]
	msr	tpidr_el0, x3
	add	x4, x2, #PCB_FPU
	fpu_load_regs x4, 3

	ldp	x19, x20, [x2, #PCB_X19]
	ldp	x21, x22, [x2, #PCB_X21]
	ldp	x23, x24, [x2, #PCB_X23]
	ldp	x25, x26, [x2, #PCB_X25]
	ldp	x27, x28, [x2, #PCB_X27]
	ldr	x29, [x2, #PCB_X29]
	ldr	x30, [x2, #PCB_LR]
	ldr	x3, [x2, #PCB_SP]
	mov	sp, x3
	mov	x0, x1				/* return the old thread */
	ret
END(cpu_heavy_restore)

/*
 * cpu_exit_switch(struct thread *ntd)
 *
 *	Switch away from an exiting thread for good: nothing is saved.
 *	Its address space may be freed once it is gone, so first load
 *	the kernel's TTBR0.
 *
 *	Entry: x0 = new thread.  The restore function gets x0 = new and
 *	x1 = old thread.
 */
ENTRY(cpu_exit_switch)
	adrp	x3, arm64_kernel_ttbr0
	ldr	x3, [x3, :lo12:arm64_kernel_ttbr0]
	mrs	x4, ttbr0_el1
	cmp	x3, x4
	b.eq	1f
	msr	ttbr0_el1, x3
	isb
	dsb	ishst
	tlbi	vmalle1
	dsb	nsh
	isb
1:
	ldr	x1, [x18, #GD_CURTHREAD]	/* x1 = old thread */
	str	x0, [x18, #GD_CURTHREAD]
	ldr	x3, [x0, #TD_SP]
	mov	sp, x3
	ldr	x30, [sp]
	ret
END(cpu_exit_switch)

/*
 * cpu_kthread_restore()
 *
 *	One-time restore function for kernel threads.  This is used to
 *	bootstrap into a new kernel thread.  After the initial entry,
 *	cpu_lwkt_switch() will be used for switching.
 *
 *	The PCB contains:
 *	  pcb_x19 = argument to thread function
 *	  pcb_x20 = return function (called when thread function returns)
 *	  pcb_lr  = thread function to call
 *
 *	Entry: x0 = new thread (already set as curthread)
 *	       x1 = old thread (for lwkt_switch_return)
 */
ENTRY(cpu_kthread_restore)
	/*
	 * Set up a NULL frame pointer for backtraces.
	 */
	mov	x29, #0

	/*
	 * Pop the restore address placeholder from the stack.
	 */
	add	sp, sp, #16

	/*
	 * Save the new thread pointer and call lwkt_switch_return
	 * to clean up the old thread.
	 */
	mov	x19, x0			/* save newtd */
	mov	x0, x1			/* arg0 = oldtd */
	bl	lwkt_switch_return

	/*
	 * Decrement the critical section count (we entered in a critical
	 * section).
	 */
	ldr	w2, [x19, #TD_CRITCOUNT]
	sub	w2, w2, #1
	str	w2, [x19, #TD_CRITCOUNT]

	/*
	 * Load the thread function, argument, and return function from PCB.
	 *   pcb_x19 = argument
	 *   pcb_x20 = return function (e.g., lwkt_exit)
	 *   pcb_lr  = thread function
	 */
	ldr	x2, [x19, #TD_PCB]
	ldr	x0, [x2, #PCB_X19]	/* argument in x0 */
	ldr	x30, [x2, #PCB_X20]	/* return function in lr (x30) */
	ldr	x1, [x2, #PCB_LR]	/* thread function in x1 */

	/*
	 * Jump to the thread function. When it returns (via 'ret'),
	 * it will return to the address in lr (x30), which is rfunc
	 * (typically lwkt_exit or kthread_exit).
	 */
	br	x1
END(cpu_kthread_restore)

/*
 * savectx(struct pcb *pcb)
 *
 *	Save the current processor state to the PCB.
 *	Used for things like core dumps.
 */
ENTRY(savectx)
	/* x0 = pcb pointer */

	/* Save callee-saved registers */
	str	x19, [x0, #PCB_X19]
	str	x20, [x0, #PCB_X20]
	str	x21, [x0, #PCB_X21]
	str	x22, [x0, #PCB_X22]
	str	x23, [x0, #PCB_X23]
	str	x24, [x0, #PCB_X24]
	str	x25, [x0, #PCB_X25]
	str	x26, [x0, #PCB_X26]
	str	x27, [x0, #PCB_X27]
	str	x28, [x0, #PCB_X28]
	str	x29, [x0, #PCB_X29]
	str	x30, [x0, #PCB_LR]

	/* Save stack pointer */
	mov	x1, sp
	str	x1, [x0, #PCB_SP]

	ret
END(savectx)
