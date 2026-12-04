/*-
 * Copyright (c) 1990 The Regents of the University of California.
 * Copyright (c) 2003 Peter Wemm.
 * Copyright (c) 2026 The DragonFly Project.
 * All rights reserved.
 *
 * This code is derived from software contributed to Berkeley by
 * William Jolitz.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the University nor the names of its contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE REGENTS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE REGENTS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#ifndef _MACHINE_PCB_H_
#define _MACHINE_PCB_H_

#ifndef _SYS_TYPES_H_
#include <sys/types.h>
#endif

/*
 * User FP/SIMD state: q0-q31, FPCR and FPSR.  The layout is used by
 * fpu_save()/fpu_restore() and the switch code (swtch.s).
 */
struct pcb_fpu {
	__uint128_t	fp_q[32];
	uint32_t	fp_fpcr;
	uint32_t	fp_fpsr;
	uint64_t	fp_pad;
} __aligned(16);

struct pcb {
	/*
	 * Callee-saved registers (x19-x28).
	 * These must be preserved across function calls per AAPCS64.
	 */
	register_t	pcb_x19;
	register_t	pcb_x20;
	register_t	pcb_x21;
	register_t	pcb_x22;
	register_t	pcb_x23;
	register_t	pcb_x24;
	register_t	pcb_x25;
	register_t	pcb_x26;
	register_t	pcb_x27;
	register_t	pcb_x28;

	/*
	 * Frame pointer and link register.
	 */
	register_t	pcb_x29;	/* Frame pointer (fp) */
	register_t	pcb_lr;		/* Link register (x30) - return address */

	/*
	 * Stack pointer.
	 */
	register_t	pcb_sp;

	/*
	 * Fault handler address for copyin/copyout.
	 */
	register_t	pcb_onfault;

	/*
	 * PCB flags.
	 */
	uint32_t	pcb_flags;
#define	PCB_SINGLE_STEP_SHIFT	0
#define	PCB_SINGLE_STEP		(1 << PCB_SINGLE_STEP_SHIFT)
#define	PCB_EXECED		(1 << 1)	/* exec_setregs() ran */

	/*
	 * User context switched by cpu_heavy_switch()/cpu_heavy_restore():
	 * the TLS register, and TTBR0 for the process's address space
	 * (0 for none, which leaves the kernel's TTBR0 loaded).
	 */
	register_t	pcb_tpidr_el0;
	register_t	pcb_ttbr0;

	/*
	 * FP/SIMD registers of a heavy weight thread, saved by
	 * cpu_heavy_switch and loaded by cpu_heavy_restore.  While the
	 * thread runs they live in the hardware registers.
	 */
	struct pcb_fpu	pcb_fpu;
};

#ifdef _KERNEL
void	fpu_save(struct pcb_fpu *);
void	fpu_restore(struct pcb_fpu *);
void	fpu_zero(void);
#endif

#ifdef _KERNEL
void	savectx(struct pcb *);
#endif

#endif /* _MACHINE_PCB_H_ */
