/*
 * Copyright (c) 2003 Peter Wemm.
 * Copyright (c) 1990 The Regents of the University of California.
 * Copyright (c) 2008-2018 The DragonFly Project.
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
 *
 *	from: @(#)frame.h	5.2 (Berkeley) 1/18/91
 * $FreeBSD: src/sys/amd64/include/frame.h,v 1.26 2003/11/08 04:39:22 peter Exp $
 */

#ifndef _CPU_FRAME_H_
#define _CPU_FRAME_H_

#include <sys/types.h>

/*
 * Exception frame, built by the vector code in exception.S.  The layout
 * is FreeBSD's: x30 is tf_lr, tf_x[] holds x0-x29.  tf_sp is the stack
 * pointer of the interrupted context (SP_EL0 for a trap from EL0).
 */
struct trapframe {
	uint64_t	tf_sp;
	uint64_t	tf_lr;
	uint64_t	tf_elr;
	uint64_t	tf_spsr;
	uint64_t	tf_esr;
	uint64_t	tf_far;
	uint64_t	tf_x[30];
	uint64_t	tf_trapno;	/* MI vkernel code clears it */
	uint64_t	tf_pad;		/* keeps the frame 16-byte aligned */
};

/*
 * Interrupt frame for the MI interrupt and clock code.  It starts with
 * the trapframe layout, so the IRQ path hands the systimer code its trap
 * frame cast to an intrframe; if_vec (the interrupt number read by
 * ithread_fast_handler()) is not part of that frame and only valid in an
 * intrframe built in full.
 */
struct intrframe {
	uint64_t	tf_sp;
	uint64_t	tf_lr;
	uint64_t	tf_elr;
	uint64_t	tf_spsr;
	uint64_t	tf_esr;
	uint64_t	tf_far;
	uint64_t	tf_x[30];
	uint64_t	tf_trapno;
	uint64_t	tf_pad;
	uint64_t	if_vec;
};

int	kdb_trap(int, int, struct trapframe *);

#endif /* _CPU_FRAME_H_ */
