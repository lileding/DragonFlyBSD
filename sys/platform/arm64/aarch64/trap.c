/*
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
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

/*
 * Synchronous exception handling for arm64, called from exception.S with
 * the trap frame of the interrupted context.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/proc.h>
#include <sys/signalvar.h>
#include <sys/thread.h>

#include <vm/vm.h>
#include <vm/pmap.h>
#include <vm/vm_extern.h>
#include <vm/vm_kern.h>
#include <vm/vm_map.h>
#include <vm/vm_param.h>

#include <machine/armreg.h>
#include <machine/cpu.h>
#include <machine/frame.h>
#include <machine/md_var.h>
#include <machine/pcb.h>

void	do_el1h_sync(struct thread *td, struct trapframe *frame);
void	do_el0_sync(struct thread *td, struct trapframe *frame);
void	do_serror(struct trapframe *frame);
void	unhandled_exception(struct trapframe *frame);

static const char *
exception_name(uint32_t ec)
{
	switch (ec) {
	case EXCP_UNKNOWN:	return ("unknown instruction");
	case EXCP_TRAP_WFI_WFE:	return ("trapped WFI/WFE");
	case EXCP_FP_SIMD:	return ("FP/SIMD access");
	case EXCP_BTI:		return ("branch target");
	case EXCP_ILL_STATE:	return ("illegal execution state");
	case EXCP_SVC32:	return ("svc (AArch32)");
	case EXCP_SVC64:	return ("svc");
	case EXCP_HVC:		return ("hvc");
	case EXCP_MSR:		return ("trapped msr/mrs");
	case EXCP_SVE:		return ("SVE access");
	case EXCP_FPAC:		return ("pointer authentication");
	case EXCP_INSN_ABORT_L:	return ("instruction abort (EL0)");
	case EXCP_INSN_ABORT:	return ("instruction abort");
	case EXCP_PC_ALIGN:	return ("PC alignment");
	case EXCP_DATA_ABORT_L:	return ("data abort (EL0)");
	case EXCP_DATA_ABORT:	return ("data abort");
	case EXCP_SP_ALIGN:	return ("SP alignment");
	case EXCP_TRAP_FP:	return ("FP exception");
	case EXCP_SERROR:	return ("SError");
	case EXCP_BRKPT_EL0:
	case EXCP_BRKPT_EL1:	return ("hardware breakpoint");
	case EXCP_SOFTSTP_EL0:
	case EXCP_SOFTSTP_EL1:	return ("software step");
	case EXCP_WATCHPT_EL0:
	case EXCP_WATCHPT_EL1:	return ("watchpoint");
	case EXCP_BRK:		return ("brk");
	default:		return ("reserved");
	}
}

/*
 * Fault status of an instruction or data abort (the DFSC/IFSC field).
 */
static const char *
fault_status_name(uint32_t fsc)
{
	switch (fsc) {
	case ISS_DATA_DFSC_ASF_L0:
	case ISS_DATA_DFSC_ASF_L1:
	case ISS_DATA_DFSC_ASF_L2:
	case ISS_DATA_DFSC_ASF_L3:	return ("address size fault");
	case ISS_DATA_DFSC_TF_L0:
	case ISS_DATA_DFSC_TF_L1:
	case ISS_DATA_DFSC_TF_L2:
	case ISS_DATA_DFSC_TF_L3:	return ("translation fault");
	case ISS_DATA_DFSC_AFF_L1:
	case ISS_DATA_DFSC_AFF_L2:
	case ISS_DATA_DFSC_AFF_L3:	return ("access flag fault");
	case ISS_DATA_DFSC_PF_L1:
	case ISS_DATA_DFSC_PF_L2:
	case ISS_DATA_DFSC_PF_L3:	return ("permission fault");
	case ISS_DATA_DFSC_EXT:		return ("synchronous external abort");
	case ISS_DATA_DFSC_ALIGN:	return ("alignment fault");
	case ISS_DATA_DFSC_TLB_CONFLICT: return ("TLB conflict");
	default:			return ("other fault");
	}
}

static void
print_trapframe(struct trapframe *frame)
{
	int i;

	for (i = 0; i < 30; i += 2) {
		kprintf(" x%-2d 0x%016jx  x%-2d 0x%016jx\n",
		    i, (uintmax_t)frame->tf_x[i],
		    i + 1, (uintmax_t)frame->tf_x[i + 1]);
	}
	kprintf(" lr  0x%016jx  sp  0x%016jx\n",
	    (uintmax_t)frame->tf_lr, (uintmax_t)frame->tf_sp);
	kprintf(" elr 0x%016jx  spsr 0x%08jx\n",
	    (uintmax_t)frame->tf_elr, (uintmax_t)frame->tf_spsr);
	kprintf(" esr 0x%08jx  far 0x%016jx\n",
	    (uintmax_t)frame->tf_esr, (uintmax_t)frame->tf_far);
}

/*
 * An exception nothing handles: report it and panic.
 */
static void __dead2
trap_fatal(struct trapframe *frame, const char *where)
{
	thread_t td = curthread;
	uint32_t esr = frame->tf_esr;
	uint32_t ec = ESR_ELx_EXCEPTION(esr);

	kprintf("\nFatal %s exception: %s (EC 0x%02x)\n",
	    where, exception_name(ec), ec);
	switch (ec) {
	case EXCP_INSN_ABORT_L:
	case EXCP_INSN_ABORT:
	case EXCP_DATA_ABORT_L:
	case EXCP_DATA_ABORT:
		kprintf("%s%s at address 0x%016jx\n",
		    fault_status_name(esr & ISS_DATA_DFSC_MASK),
		    (ec == EXCP_DATA_ABORT_L || ec == EXCP_DATA_ABORT) ?
		    ((esr & ISS_DATA_WnR) ? " on write" : " on read") : "",
		    (uintmax_t)frame->tf_far);
		break;
	default:
		break;
	}
	kprintf("thread %p (%s), pc 0x%016jx\n",
	    td, (td != NULL) ? td->td_comm : "?", (uintmax_t)frame->tf_elr);
	print_trapframe(frame);
	panic("%s %s at pc 0x%jx", where, exception_name(ec),
	    (uintmax_t)frame->tf_elr);
}

/*
 * Abort status codes that vm_fault() can resolve.
 */
static int
abort_is_vm_fault(uint32_t fsc)
{
	switch (fsc) {
	case ISS_DATA_DFSC_TF_L0:
	case ISS_DATA_DFSC_TF_L1:
	case ISS_DATA_DFSC_TF_L2:
	case ISS_DATA_DFSC_TF_L3:
	case ISS_DATA_DFSC_AFF_L1:
	case ISS_DATA_DFSC_AFF_L2:
	case ISS_DATA_DFSC_AFF_L3:
	case ISS_DATA_DFSC_PF_L1:
	case ISS_DATA_DFSC_PF_L2:
	case ISS_DATA_DFSC_PF_L3:
		return (1);
	default:
		return (0);
	}
}

/*
 * Instruction and data aborts, from EL0 (usermode) or EL1: resolve the
 * fault with vm_fault().  A kernel access to a user address uses the
 * current lwp's map; if the fault cannot be resolved, the access is
 * failed with EFAULT through pcb_onfault when the copy routine set one.
 */
static void
abort_handler(struct thread *td, struct trapframe *frame, int usermode)
{
	uint64_t esr = frame->tf_esr;
	uint32_t ec = ESR_ELx_EXCEPTION(esr);
	vm_offset_t va = trunc_page(frame->tf_far);
	struct lwp *lp = td->td_lwp;
	struct vmspace *vm;
	vm_map_t map;
	vm_prot_t ftype;
	int fault_flags;
	int rv = KERN_FAILURE;

	if (!abort_is_vm_fault(esr & ISS_DATA_DFSC_MASK) ||
	    td->td_gd->gd_intr_nesting_level != 0) {
		goto fatal;
	}

	if (ec == EXCP_INSN_ABORT || ec == EXCP_INSN_ABORT_L)
		ftype = VM_PROT_EXECUTE;
	else if ((esr & ISS_DATA_WnR) && (esr & ISS_DATA_CM) == 0)
		ftype = VM_PROT_WRITE;
	else
		ftype = VM_PROT_READ;

	if (frame->tf_far >= VM_MAX_USER_ADDRESS) {
		if (usermode)
			goto nogo;
		map = kernel_map;
	} else {
		vm = (lp != NULL) ? lp->lwp_vmspace : NULL;
		if (vm == NULL)
			goto nogo;
		map = &vm->vm_map;
	}

	/* vm_fault() may block: allow interrupts if the context did */
	if ((frame->tf_spsr & PSR_I) == 0)
		cpu_enable_intr();

	if (map != kernel_map) {
		PHOLD(lp->lwp_proc);
		fault_flags = 0;
		if (usermode)
			fault_flags |= VM_FAULT_BURST | VM_FAULT_USERMODE;
		if (ftype & VM_PROT_WRITE)
			fault_flags |= VM_FAULT_DIRTY;
		else
			fault_flags |= VM_FAULT_NORMAL;
		rv = vm_fault(map, va, ftype, fault_flags);
		PRELE(lp->lwp_proc);
	} else {
		rv = vm_fault(map, va, ftype, VM_FAULT_NORMAL);
	}
	if (rv == KERN_SUCCESS)
		return;

nogo:
	if (!usermode) {
		if (td->td_pcb->pcb_onfault != 0) {
			frame->tf_elr = td->td_pcb->pcb_onfault;
			frame->tf_x[0] = EFAULT;
			return;
		}
		goto fatal;
	}
	trapsignal(lp, (ftype & VM_PROT_WRITE) && rv == KERN_PROTECTION_FAILURE ?
	    SIGBUS : SIGSEGV, 0);
	return;

fatal:
	trap_fatal(frame, usermode ? "user" : "kernel");
}

/*
 * Synchronous exception taken from EL1.
 */
void
do_el1h_sync(struct thread *td, struct trapframe *frame)
{
	switch (ESR_ELx_EXCEPTION(frame->tf_esr)) {
	case EXCP_DATA_ABORT:
		abort_handler(td, frame, 0);
		break;
	default:
		trap_fatal(frame, "kernel");
	}
}

/*
 * Synchronous exception taken from EL0.
 */
void
do_el0_sync(struct thread *td, struct trapframe *frame)
{
	switch (ESR_ELx_EXCEPTION(frame->tf_esr)) {
	case EXCP_INSN_ABORT_L:
	case EXCP_DATA_ABORT_L:
		abort_handler(td, frame, 1);
		break;
	default:
		trap_fatal(frame, "user");
	}
}

void
do_serror(struct trapframe *frame)
{
	kprintf("\nSError interrupt\n");
	print_trapframe(frame);
	panic("SError interrupt at pc 0x%jx", (uintmax_t)frame->tf_elr);
}

/*
 * EL1t vectors, FIQs and AArch32 exceptions: not used.
 */
void
unhandled_exception(struct trapframe *frame)
{
	kprintf("\nUnhandled exception (spsr 0x%08jx)\n",
	    (uintmax_t)frame->tf_spsr);
	print_trapframe(frame);
	panic("unhandled exception at pc 0x%jx", (uintmax_t)frame->tf_elr);
}

/*
 * A new lwp's first return to user mode, from fork_trampoline: fork()
 * returns 0 in the child.
 */
void
fork_return(struct lwp *lp, struct trapframe *frame)
{
	frame->tf_x[0] = 0;
	frame->tf_x[1] = 1;
	frame->tf_spsr &= ~PSR_C;
	generic_lwp_return(lp, frame);
}

/*
 * Return to user mode of a new lwp.  Needs the user return path.
 */
void
generic_lwp_return(struct lwp *lp __unused, struct trapframe *frame __unused)
{
	panic("generic_lwp_return: no user mode return yet");
}
