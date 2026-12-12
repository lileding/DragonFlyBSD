/*-
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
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
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE,
 * EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "assym.h"

.equ	BOOT_STACK_SIZE, 16384
/*
 * ARM64 Kernel Entry Point (Stub)
 *
 * Minimal kernel entry for MVP Part 2/3. It receives control from the EFI
 * loader, sets up a basic identity-mapped page table, enables the MMU,
 * prints a message to the PL011 UART, and halts.
 *
 * Entry:
 *   x0 = modulep (pointer to preload metadata)
 */

.equ	SCTLR_M, 0x00000001
.equ	SCTLR_C, 0x00000004
.equ	SCTLR_I, 0x00001000
.equ	SCTLR_RES1, 0x30d00900
.equ	SCTLR_MMU_OFF, SCTLR_RES1
/*
 * MMU, caches and alignment checks as before, plus the EL0 controls:
 * DZE (14), UCT (15), nTWI (16), nTWE (18) and UCI (26) let user mode
 * use DC ZVA, read CTR_EL0, run WFI/WFE and clean/invalidate caches by
 * VA without trapping.
 */
.equ	SCTLR_MMU_ON, 0x30d01905 | (1 << 14) | (1 << 15) | (1 << 16) | \
	(1 << 18) | (1 << 26)

.equ	TCR_VALUE, 0xb5103510

/*
 * MAIR_EL1 - Memory Attribute Indirection Register
 * Must match VM_MEMATTR_* indices in machine/vm.h:
 *   Index 0: Device-nGnRnE (0x00)
 *   Index 1: Normal Non-cacheable (0x44)
 *   Index 2: Normal Write-back (0xff)
 *   Index 3: Normal Write-through (0xbb)
 *   Index 4: Device-nGnRE (0x04)
 */
.equ	MAIR_VALUE, 0x000004bbff4400

.equ	PTE_BLOCK, 0x1
.equ	PTE_TABLE, 0x3
.equ	PTE_AF, 0x400
.equ	PTE_SH_INNER, 0x300
.equ	PTE_AP_RO, 0x80
.equ	PTE_ATTRIDX_NORMAL, 0x8		/* Index 2 (write-back) << 2 */
.equ	PTE_PXN, 0x0020000000000000
.equ	PTE_UXN, 0x0040000000000000

/*
 * PTE flags for block mappings (using MAIR index 2 = write-back):
 *   Bits [1:0]  = 0x1  (block descriptor)
 *   Bits [4:2]  = 0x2  (MAIR index 2 = write-back)
 *   Bits [9:8]  = 0x3  (inner shareable)
 *   Bit  [10]   = 0x1  (access flag)
 *   Bit  [53]   = PXN (privileged execute never)
 *   Bit  [54]   = UXN (user execute never)
 */

.equ	KERNBASE, 0xffffff8000000000
/*
 * KERN_LOAD is no longer hardcoded - we detect the physical load address
 * at runtime using get_load_phys_addr. The loader may place the kernel
 * anywhere in physical memory (e.g., 0x40000000, 0x56200000, etc.)
 */

/*
 * Export kernbase symbol for the linker.
 * The linker script (ldscript.aarch64) links the kernel at
 * kernbase + SIZEOF_HEADERS, the kernel's virtual link address.
 */
	.globl	kernbase
	.set	kernbase, KERNBASE

	.text
	.globl	_start
	.type	_start, @function

_start:
	/*
	 * Save modulep in a callee-saved register in case we need it later.
	 * For now, we just print and halt.
	 */
	mov	x19, x0			/* Save modulep */

	/* Ensure MMU and caches are off before reprogramming TTBRs */
	mrs	x1, sctlr_el1
	bic	x1, x1, #SCTLR_M
	bic	x1, x1, #SCTLR_C
	bic	x1, x1, #SCTLR_I
	msr	sctlr_el1, x1
	isb

	/*
	 * Get the physical address we were loaded at.
	 * Result is stored in x28 (callee-saved).
	 */
	bl	get_load_phys_addr

	/*
	 * Zero the BSS section BEFORE creating page tables.
	 * The page tables (ttbr0_l0, etc.) are in BSS, so we must zero BSS
	 * first, then build the page tables into the zeroed memory.
	 * With MMU off, we access physical memory directly.
	 *
	 * The linker provides __bss_start and __bss_end as virtual addresses
	 * (linked at KERNBASE = 0xffffff8000000000). We must convert them
	 * to physical addresses: PA = VA - KERNBASE + x28
	 */
	ldr	x15, .Lbss_start	/* x15 = __bss_start (VA) */
	ldr	x14, .Lbss_end		/* x14 = __bss_end (VA) */
	ldr	x16, =KERNBASE
	sub	x15, x15, x16		/* x15 = offset from KERNBASE */
	add	x15, x15, x28		/* x15 = physical address of BSS start */
	sub	x14, x14, x16		/* x14 = offset from KERNBASE */
	add	x14, x14, x28		/* x14 = physical address of BSS end */
1:
	cmp	x15, x14
	b.hs	2f
	stp	xzr, xzr, [x15], #16
	b	1b
2:

	/* Build minimal identity page tables and enable MMU */
	bl	create_pagetables
	adrp	x3, ttbr1_l0
	add	x3, x3, :lo12:ttbr1_l0
	bl	start_mmu

	/*
	 * MMU is now on with both TTBR0 (identity) and TTBR1 (kernel) active.
	 * We're still running at low (physical) addresses via TTBR0.
	 *
	 * To make the kernel run at high virtual addresses, we need to
	 * jump to the kernel's linked address (KERNBASE-based).
	 *
	 * Load the high VA of the continuation point from a literal pool
	 * and branch to it. After this, PC will be at a high VA, and all
	 * PC-relative addressing will give high VAs.
	 */
	ldr	x15, .Lvirtdone
	br	x15

	/*
	 * Execution continues here at high VA (0xffffff80...).
	 * Now PC-relative addressing (adrp/add) gives kernel VAs.
	 */
virtdone:
	/* Set up a temporary stack for early C code (now at high VA) */
	adrp	x1, initstack_end
	add	x1, x1, :lo12:initstack_end
	mov	sp, x1

	/*
	 * Store the physical load address (x28) to arm64_kern_physbase.
	 * Now that we're at high VA, adrp/add gives the kernel VA of the
	 * variable, which is correct since the page tables map it.
	 */
	adrp	x1, arm64_kern_physbase
	add	x1, x1, :lo12:arm64_kern_physbase
	str	x28, [x1]

	/* Call early C entry with modulep */
	mov	x0, x19
	bl	initarm

	/*
	 * initarm() returns the kernel stack pointer (thread0.td_pcb).
	 * This should now be a high VA (0xffffff80...).
	 * Set SP to this value before calling mi_startup().
	 */
	mov	sp, x0

	/*
	 * Call mi_startup() to run SYSINIT entries.
	 * This never returns - it eventually calls cpu_idle().
	 */
	bl	mi_startup

	/* Should not reach here */
	b	halt

	/*
	 * Halt: infinite loop with WFI (Wait For Interrupt)
	 * This is the proper way to halt on ARM64
	 */
halt:
	wfi
	b	halt

	/* Literal pool for addresses */
	.align	3
.Lvirtdone:
	.quad	virtdone
.Lbss_start:
	.quad	__bss_start
.Lbss_end:
	.quad	__bss_end

/*
 * Get the physical address the kernel was loaded at.
 * This allows the kernel to be position-independent - the loader can
 * place it anywhere in physical memory.
 *
 * Returns: x28 = physical address of KERNBASE (our load address)
 */
get_load_phys_addr:
	/* Load the offset of get_load_phys_addr from KERNBASE */
	ldr	x28, =(get_load_phys_addr - KERNBASE)
	/* Load the physical address of get_load_phys_addr (PC-relative) */
	adr	x29, get_load_phys_addr
	/* Find the physical address of KERNBASE, i.e. our load address */
	sub	x28, x29, x28
	ret

create_pagetables:
	/*
	 * x28 = physical load address (set by get_load_phys_addr)
	 *
	 * We build:
	 * TTBR0: Identity map (PA == VA) for device and RAM regions
	 * TTBR1: Kernel virtual map (VA = KERNBASE maps to PA = x28)
	 */
	adrp	x1, ttbr0_l0
	add	x1, x1, :lo12:ttbr0_l0
	adrp	x2, ttbr0_l1
	add	x2, x2, :lo12:ttbr0_l1
	mov	x3, xzr
	mov	x4, #0

	/* Clear L0/L1 tables for TTBR0/TTBR1 (5 pages total) */
1:
	stp	x3, x3, [x1], #16
	add	x4, x4, #16
	cmp	x4, #(4096 * 5)
	b.lo	1b

	/* TTBR0: L0 entry 0 -> L1 table */
	adrp	x1, ttbr0_l0
	add	x1, x1, :lo12:ttbr0_l0
	adrp	x2, ttbr0_l1
	add	x2, x2, :lo12:ttbr0_l1
	orr	x3, x2, #PTE_TABLE
	str	x3, [x1]

	/* L1 entry for the 1GB block containing our load address */
	lsr	x4, x28, #30		/* Get 1GB index */
	and	x4, x4, #0x1ff
	lsl	x5, x4, #30		/* PA of 1GB block start */
	ldr	x6, =0x0000000000000709	/* Block attrs: MAIR idx 2 (normal), SH=IS, AF */
	orr	x3, x5, x6
	lsl	x4, x4, #3		/* Byte offset in L1 table */
	str	x3, [x2, x4]

	/* TTBR1: L0 entry 511 -> L1 table (for VA 0xffffff80xxxxxxxx) */
	adrp	x1, ttbr1_l0
	add	x1, x1, :lo12:ttbr1_l0
	adrp	x2, ttbr1_l1
	add	x2, x2, :lo12:ttbr1_l1
	orr	x3, x2, #PTE_TABLE
	str	x3, [x1, #4088]

	/* TTBR1: L1 entry 0 -> L2 table */
	adrp	x1, ttbr1_l1
	add	x1, x1, :lo12:ttbr1_l1
	adrp	x2, ttbr1_l2
	add	x2, x2, :lo12:ttbr1_l2
	orr	x3, x2, #PTE_TABLE
	str	x3, [x1]

	/*
	 * TTBR1 L2 entries: Map kernel using x28 as base physical address.
	 * We map multiple 2MB blocks to cover the kernel.
	 *
	 * L2 entry format:
	 *   [47:21] = Physical address (2MB aligned)
	 *   [11:10] = SH (shareability)
	 *   [10]    = AF (access flag)
	 *   [9:8]   = AP (access permissions)
	 *   [4:2]   = AttrIndx (MAIR index)
	 *   [1:0]   = Descriptor type (0b01 = block)
	 *
	 * We map 16MB (8 x 2MB blocks) to cover the kernel and early data.
	 * All blocks are RW/executable for now - proper text/data separation
	 * can be added later when we know the kernel layout.
	 */
	
	/* Align load address to 2MB boundary */
	mov	x5, x28
	bic	x5, x5, #0x1fffff

	/* L2 entries 0-7: kernel (RW, executable) */
	ldr	x4, =0x0000000000000709	/* Block attrs: MAIR idx 2, SH=IS, AF, RW, executable */
	mov	x6, #8			/* 8 blocks */
2:
	mov	x3, x5
	orr	x3, x3, x4
	str	x3, [x2], #8
	add	x5, x5, #0x200000	/* Next 2MB block */
	subs	x6, x6, #1
	b.ne	2b

	ret

start_mmu:
	dsb	sy

	ldr	x0, =exception_vectors
	msr	vbar_el1, x0

	adrp	x0, ttbr0_l0
	add	x0, x0, :lo12:ttbr0_l0
	msr	ttbr0_el1, x0
	msr	ttbr1_el1, x3
	isb

	tlbi	vmalle1
	dsb	sy
	isb

	ldr	x0, =MAIR_VALUE
	msr	mair_el1, x0
	/* Match IPS to PARange, capped at 48 bits for our descriptors. */
	mrs	x1, id_aa64mmfr0_el1
	and	x1, x1, #0xf
	mov	x2, #5
	cmp	x1, x2
	csel	x1, x1, x2, ls
	ldr	x0, =TCR_VALUE
	orr	x0, x0, x1, lsl #32
	msr	tcr_el1, x0
	isb

	ldr	x0, =SCTLR_MMU_ON
	msr	sctlr_el1, x0
	isb

	ret

	.size	_start, . - _start

	/* PSCI CPU_ON enters at the physical address with gd in x0. */
	.globl	mpentry
	.type	mpentry, @function
mpentry:
	msr	daifset, #0xf
	msr	spsel, #1
	mov	x18, x0
	msr	tpidr_el1, x18
	mov	x1, #(3 << 20)
	msr	cpacr_el1, x1
	adrp	x3, arm64_ttbr1_candidate
	ldr	x3, [x3, :lo12:arm64_ttbr1_candidate]
	bl	start_mmu
	ldr	x1, =.Lap_virtual
	br	x1
.Lap_virtual:
	mov	x29, xzr
	ldr	x0, [x18, #GD_CURTHREAD]
	ldr	x1, [x0, #TD_SP]
	mov	sp, x1
	b	cpu_idle_restore
	.size	mpentry, . - mpentry

	.bss
	.p2align	12
initstack:
	.space	BOOT_STACK_SIZE
initstack_end:
	.p2align	12
	.global	ttbr0_l0
ttbr0_l0:
	.space	4096
	.global	ttbr0_l1
ttbr0_l1:
	.space	4096
	.global	ttbr1_l0
ttbr1_l0:
	.space	4096
	.global	ttbr1_l1
ttbr1_l1:
	.space	4096
	.global	ttbr1_l2
ttbr1_l2:
	.space	4096
