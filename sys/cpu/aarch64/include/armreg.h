/*-
 * Copyright (c) 2013, 2014 Andrew Turner
 * Copyright (c) 2015,2021 The FreeBSD Foundation
 *
 * Portions of this software were developed by Andrew Turner
 * under sponsorship from the FreeBSD Foundation.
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
 * AArch64 system register fields used by the DragonFly arm64 kernel.
 * A subset of FreeBSD's <machine/armreg.h>; add definitions from it as
 * they become needed.
 */

#ifndef _CPU_ARMREG_H_
#define	_CPU_ARMREG_H_

#define	INSN_SIZE		4

/* DAIF immediates for msr daifset/daifclr */
#define	DAIF_D			(1 << 3)
#define	DAIF_A			(1 << 2)
#define	DAIF_I			(1 << 1)
#define	DAIF_F			(1 << 0)
#define	DAIF_ALL		(DAIF_D | DAIF_A | DAIF_I | DAIF_F)
#define	DAIF_INTR		(DAIF_I | DAIF_F)	/* All exceptions that pass */
							/* through the intr framework */

/* ESR_ELx - Exception Syndrome Register */
#define	ESR_ELx_ISS_MASK	0x01ffffff
#define	 ISS_INSN_FnV		(0x01 << 10)
#define	 ISS_INSN_EA		(0x01 << 9)
#define	 ISS_INSN_S1PTW		(0x01 << 7)
#define	 ISS_INSN_IFSC_MASK	(0x1f << 0)

#define	 ISS_DATA_ISV_SHIFT	24
#define	 ISS_DATA_ISV		(0x01 << ISS_DATA_ISV_SHIFT)
#define	 ISS_DATA_CM		(0x01 << 8)
#define	 ISS_DATA_WnR_SHIFT	6
#define	 ISS_DATA_WnR		(0x01 << ISS_DATA_WnR_SHIFT)
#define	 ISS_DATA_DFSC_MASK	(0x3f << 0)
#define	 ISS_DATA_DFSC_ASF_L0	(0x00 << 0)
#define	 ISS_DATA_DFSC_ASF_L1	(0x01 << 0)
#define	 ISS_DATA_DFSC_ASF_L2	(0x02 << 0)
#define	 ISS_DATA_DFSC_ASF_L3	(0x03 << 0)
#define	 ISS_DATA_DFSC_TF_L0	(0x04 << 0)
#define	 ISS_DATA_DFSC_TF_L1	(0x05 << 0)
#define	 ISS_DATA_DFSC_TF_L2	(0x06 << 0)
#define	 ISS_DATA_DFSC_TF_L3	(0x07 << 0)
#define	 ISS_DATA_DFSC_AFF_L1	(0x09 << 0)
#define	 ISS_DATA_DFSC_AFF_L2	(0x0a << 0)
#define	 ISS_DATA_DFSC_AFF_L3	(0x0b << 0)
#define	 ISS_DATA_DFSC_PF_L1	(0x0d << 0)
#define	 ISS_DATA_DFSC_PF_L2	(0x0e << 0)
#define	 ISS_DATA_DFSC_PF_L3	(0x0f << 0)
#define	 ISS_DATA_DFSC_EXT	(0x10 << 0)
#define	 ISS_DATA_DFSC_ALIGN	(0x21 << 0)
#define	 ISS_DATA_DFSC_TLB_CONFLICT (0x30 << 0)
#define	ESR_ELx_IL		(0x01 << 25)
#define	ESR_ELx_EC_SHIFT	26
#define	ESR_ELx_EC_MASK		(0x3f << 26)
#define	ESR_ELx_EXCEPTION(esr)	(((esr) & ESR_ELx_EC_MASK) >> ESR_ELx_EC_SHIFT)
#define	 EXCP_UNKNOWN		0x00	/* Unkwn exception */
#define	 EXCP_TRAP_WFI_WFE	0x01	/* Trapped WFI or WFE */
#define	 EXCP_FP_SIMD		0x07	/* VFP/SIMD trap */
#define	 EXCP_BTI		0x0d	/* Branch Target Exception */
#define	 EXCP_ILL_STATE		0x0e	/* Illegal execution state */
#define	 EXCP_SVC32		0x11	/* SVC trap for AArch32 */
#define	 EXCP_SVC64		0x15	/* SVC trap for AArch64 */
#define	 EXCP_HVC		0x16	/* HVC trap */
#define	 EXCP_MSR		0x18	/* MSR/MRS trap */
#define	 EXCP_SVE		0x19	/* SVE trap */
#define	 EXCP_FPAC		0x1c	/* Faulting PAC trap */
#define	 EXCP_INSN_ABORT_L	0x20	/* Instruction abort, from lower EL */
#define	 EXCP_INSN_ABORT	0x21	/* Instruction abort, from same EL */
#define	 EXCP_PC_ALIGN		0x22	/* PC alignment fault */
#define	 EXCP_DATA_ABORT_L	0x24	/* Data abort, from lower EL */
#define	 EXCP_DATA_ABORT	0x25	/* Data abort, from same EL */
#define	 EXCP_SP_ALIGN		0x26	/* SP slignment fault */
#define	 EXCP_MOE		0x27	/* Memory Operation Exception */
#define	 EXCP_TRAP_FP		0x2c	/* Trapped FP exception */
#define	 EXCP_SERROR		0x2f	/* SError interrupt */
#define	 EXCP_BRKPT_EL0		0x30	/* Hardware breakpoint, from same EL */
#define	 EXCP_BRKPT_EL1		0x31	/* Hardware breakpoint, from same EL */
#define	 EXCP_SOFTSTP_EL0	0x32	/* Software Step, from lower EL */
#define	 EXCP_SOFTSTP_EL1	0x33	/* Software Step, from same EL */
#define	 EXCP_WATCHPT_EL0	0x34	/* Watchpoint, from lower EL */
#define	 EXCP_WATCHPT_EL1	0x35	/* Watchpoint, from same EL */
#define	 EXCP_BRKPT_32		0x38    /* 32bits breakpoint */
#define	 EXCP_BRK		0x3c	/* Breakpoint */

/* SCTLR_EL1 - System Control Register */
#define	SCTLR_RES1		0x30d00800	/* Reserved ARMv8.0, write 1 */
#define	SCTLR_M			(1UL << 0)
#define	SCTLR_A			(1UL << 1)
#define	SCTLR_C			(1UL << 2)
#define	SCTLR_SA		(1UL << 3)
#define	SCTLR_SA0		(1UL << 4)
#define	SCTLR_CP15BEN		(1UL << 5)
#define	SCTLR_nAA		(1UL << 6)
#define	SCTLR_ITD		(1UL << 7)
#define	SCTLR_SED		(1UL << 8)
#define	SCTLR_UMA		(1UL << 9)
#define	SCTLR_EnRCTX		(1UL << 10)
#define	SCTLR_EOS		(1UL << 11)
#define	SCTLR_I			(1UL << 12)
#define	SCTLR_EnDB		(1UL << 13)
#define	SCTLR_DZE		(1UL << 14)
#define	SCTLR_UCT		(1UL << 15)
#define	SCTLR_nTWI		(1UL << 16)
#define	SCTLR_nTWE		(1UL << 18)
#define	SCTLR_WXN		(1UL << 19)
#define	SCTLR_TSCXT		(1UL << 20)
#define	SCTLR_IESB		(1UL << 21)
#define	SCTLR_EIS		(1UL << 22)
#define	SCTLR_SPAN		(1UL << 23)
#define	SCTLR_E0E		(1UL << 24)
#define	SCTLR_EE		(1UL << 25)
#define	SCTLR_UCI		(1UL << 26)

/* SPSR_EL1 / PSTATE */
#define	PSR_M_EL0t	0x00000000UL
#define	PSR_M_EL1t	0x00000004UL
#define	PSR_M_EL1h	0x00000005UL
#define	PSR_M_64	0x00000000UL
#define	PSR_M_32	0x00000010UL
#define	PSR_M_MASK	0x0000000fUL

#define	PSR_AARCH32	0x00000010UL
#define	PSR_F		0x00000040UL
#define	PSR_I		0x00000080UL
#define	PSR_A		0x00000100UL
#define	PSR_D		0x00000200UL
#define	PSR_DAIF	(PSR_D | PSR_A | PSR_I | PSR_F)
#define	PSR_DAIF_INTR	(PSR_I | PSR_F)
#define	PSR_IL		0x00100000UL
#define	PSR_SS		0x00200000UL
#define	PSR_PAN		0x00400000UL
#define	PSR_V		0x10000000UL
#define	PSR_C		0x20000000UL
#define	PSR_Z		0x40000000UL
#define	PSR_N		0x80000000UL
#define	PSR_FLAGS	0xf0000000UL
/* PSR fields that can be set from 64-bit processes */
#define	PSR_SETTABLE_64	(PSR_FLAGS | PSR_SS)

#endif /* !_CPU_ARMREG_H_ */
