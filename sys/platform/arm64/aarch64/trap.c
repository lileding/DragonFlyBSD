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

#include "opt_ktrace.h"

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/kerneldump.h>
#include <sys/ktrace.h>
#include <sys/pioctl.h>
#include <sys/proc.h>
#include <sys/resourcevar.h>
#include <sys/signal2.h>
#include <sys/signalvar.h>
#include <sys/syscall.h>
#include <sys/sysctl.h>
#include <sys/sysent.h>
#include <sys/sysmsg.h>
#include <sys/thread.h>
#include <sys/usched.h>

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

#include <sys/thread2.h>
#include <sys/spinlock2.h>

void	do_el1h_sync(struct thread *td, struct trapframe *frame);
void	do_el0_sync(struct thread *td, struct trapframe *frame);
void	do_serror(struct trapframe *frame);
void	unhandled_exception(struct trapframe *frame);
void	arm64_ast(struct trapframe *frame);
static void arm64_syscall(struct thread *td, struct trapframe *frame);

/*
 * Returning to user mode, from pc64's trap.c.
 *
 * userenter() installs the passive release function on entry to the
 * kernel from user mode, so that the current-process designation is
 * released if the thread blocks, and picks up a changed p_ucred.
 */
static __inline void
userenter(struct thread *curtd, struct proc *curp)
{
	struct ucred *ocred;
	struct ucred *ncred;

	curtd->td_release = lwkt_passive_release;

	if (__predict_false(curtd->td_ucred != curp->p_ucred)) {
		spin_lock(&curp->p_spin);
		ncred = crhold(curp->p_ucred);
		spin_unlock(&curp->p_spin);
		ocred = curtd->td_ucred;
		curtd->td_ucred = ncred;
		if (ocred)
			crfree(ocred);
	}
}

/*
 * Handle signals, upcalls, profiling, and other AST's and/or tasks that
 * must be completed before we can return to or try to return to userland.
 */
static void
userret(struct lwp *lp, struct trapframe *frame, int sticks)
{
	struct proc *p = lp->lwp_proc;
	int sig;
	int ptok;

	/*
	 * Charge system time if profiling.  Note: times are in microseconds.
	 * This may do a copyout and block, so do it first even though it
	 * means some system time will be charged as user time.
	 */
	if (__predict_false(p->p_flags & P_PROFIL)) {
		addupc_task(p, frame->tf_elr,
			(u_int)((int)lp->lwp_thread->td_sticks - sticks));
	}

recheck:
	/*
	 * Specific on-return-to-usermode checks (LWP_MP_WEXIT,
	 * LWP_MP_VNLRU, etc).
	 */
	if (lp->lwp_mpflags & LWP_MP_URETMASK)
		lwpuserret(lp);

	/*
	 * Block here if we are in a stopped state.
	 */
	if (__predict_false(STOPLWP(p, lp))) {
		lwkt_gettoken(&p->p_token);
		tstop();
		lwkt_reltoken(&p->p_token);
		goto recheck;
	}
	while (__predict_false(dump_stop_usertds)) {
		tsleep(&dump_stop_usertds, 0, "dumpstp", 0);
	}

	/*
	 * Post any pending upcalls.
	 */
	if (__predict_false(p->p_flags & (P_SIGVTALRM | P_SIGPROF))) {
		lwkt_gettoken(&p->p_token);
		if (p->p_flags & P_SIGVTALRM) {
			p->p_flags &= ~P_SIGVTALRM;
			ksignal(p, SIGVTALRM);
		}
		if (p->p_flags & P_SIGPROF) {
			p->p_flags &= ~P_SIGPROF;
			ksignal(p, SIGPROF);
		}
		lwkt_reltoken(&p->p_token);
		goto recheck;
	}

	/*
	 * Post any pending signals.
	 *
	 * WARNING!  postsig() can exit and not return.
	 */
	if (__predict_false((sig = CURSIG_LCK_TRACE(lp, &ptok)) != 0)) {
		postsig(sig, ptok);
		goto recheck;
	}

	/*
	 * In a multi-threaded program it is possible for a thread to change
	 * signal state during a system call which temporarily changes the
	 * signal mask.  In this case postsig() might not be run and we
	 * have to restore the mask ourselves.
	 */
	if (__predict_false(lp->lwp_flags & LWP_OLDMASK)) {
		lp->lwp_flags &= ~LWP_OLDMASK;
		lp->lwp_sigmask = lp->lwp_oldsigmask;
		goto recheck;
	}
}

/*
 * Cleanup from userenter and any passive release that might have occured.
 * We must reclaim the current-process designation before we can return
 * to usermode.  We also handle both LWKT and USER reschedule requests.
 */
static __inline void
userexit(struct lwp *lp)
{
	struct thread *td = lp->lwp_thread;

	/*
	 * Handle stop requests at kernel priority.  Any requests queued
	 * after this loop will generate another AST.
	 */
	while (__predict_false(STOPLWP(lp->lwp_proc, lp))) {
		lwkt_gettoken(&lp->lwp_proc->p_token);
		tstop();
		lwkt_reltoken(&lp->lwp_proc->p_token);
	}

	/*
	 * Reduce our priority in preparation for a return to userland.  If
	 * our passive release function was still in place, our priority was
	 * never raised and does not need to be reduced.
	 */
	lwkt_passive_recover(td);

	/*
	 * Become the current user scheduled process if we aren't already,
	 * and deal with reschedule requests and other factors.
	 */
	if (lp->lwp_proc->p_usched == &usched_dfly)
		dfly_acquire_curproc(lp);
	else
		lp->lwp_proc->p_usched->acquire_curproc(lp);
}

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
 * fault with vm_fault().  The kernel only touches user memory through the
 * routines in copyinout.S, which set pcb_onfault: a kernel fault on a user
 * address without it is a bug and fatal, as on pc64.  If such a fault
 * cannot be resolved, the access fails with EFAULT through pcb_onfault.
 */
static int print_user_faults;
SYSCTL_INT(_machdep, OID_AUTO, print_user_faults, CTLFLAG_RW,
    &print_user_faults, 0,
    "Print the address and pc of user faults that raise SIGSEGV");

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

	if (!abort_is_vm_fault(esr & ISS_DATA_DFSC_MASK)) {
		/* e.g. an alignment fault */
		if (usermode) {
			trapsignal(lp, SIGBUS, BUS_ADRALN);
			return;
		}
		goto fatal;
	}
	if (td->td_gd->gd_intr_nesting_level != 0)
		goto fatal;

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
		if (!usermode && td->td_pcb->pcb_onfault == 0) {
			kprintf("Fatal user address access from kernel mode "
			    "from %s at 0x%016jx\n",
			    td->td_comm, (uintmax_t)frame->tf_elr);
			goto fatal;
		}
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
	if (print_user_faults) {
		kprintf("pid %d (%s): SIGSEGV at %#jx, pc %#jx, lr %#jx, "
		    "esr %#jx\n", lp->lwp_proc->p_pid, lp->lwp_proc->p_comm,
		    (uintmax_t)frame->tf_far, (uintmax_t)frame->tf_elr,
		    (uintmax_t)frame->tf_lr, (uintmax_t)esr);
	}
	trapsignal(lp, SIGSEGV,
	    rv == KERN_PROTECTION_FAILURE ? SEGV_ACCERR : SEGV_MAPERR);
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
	struct lwp *lp = td->td_lwp;
	int sticks;

	/* User mode always runs with interrupts enabled */
	cpu_enable_intr();

	if (ESR_ELx_EXCEPTION(frame->tf_esr) == EXCP_SVC64) {
		arm64_syscall(td, frame);
		return;
	}

	userenter(td, td->td_proc);
	sticks = (int)td->td_sticks;
	KASSERT(lp->lwp_md.md_regs == frame,
	    ("Frame mismatch %p %p", lp->lwp_md.md_regs, frame));

	/*
	 * Exceptions other than aborts have no fault address: give the
	 * signal handler the pc (sendsig() takes it from tf_far).
	 */
	switch (ESR_ELx_EXCEPTION(frame->tf_esr)) {
	case EXCP_INSN_ABORT_L:
	case EXCP_DATA_ABORT_L:
		abort_handler(td, frame, 1);
		break;
	case EXCP_PC_ALIGN:
		frame->tf_far = frame->tf_elr;
		trapsignal(lp, SIGBUS, BUS_ADRALN);
		break;
	case EXCP_SP_ALIGN:
		frame->tf_far = frame->tf_sp;
		trapsignal(lp, SIGBUS, BUS_ADRALN);
		break;
	case EXCP_BRK:
	case EXCP_BRKPT_EL0:
	case EXCP_WATCHPT_EL0:
		frame->tf_far = frame->tf_elr;
		trapsignal(lp, SIGTRAP, TRAP_BRKPT);
		break;
	case EXCP_SOFTSTP_EL0:
		frame->tf_far = frame->tf_elr;
		trapsignal(lp, SIGTRAP, TRAP_TRACE);
		break;
	case EXCP_TRAP_FP:
		frame->tf_far = frame->tf_elr;
		trapsignal(lp, SIGFPE, FPE_FLTINV);
		break;
	default:
		/*
		 * Undefined instructions, trapped system register
		 * accesses, illegal execution state and anything else
		 * user mode should not do.
		 */
		frame->tf_far = frame->tf_elr;
		trapsignal(lp, SIGILL, ILL_ILLOPC);
		break;
	}

	userret(lp, frame, sticks);
	userexit(lp);
}

/*
 * System call, from svc #0 in EL0; pc64's syscall2().
 *
 * The convention is FreeBSD arm64's: the number in x8, arguments in
 * x0-x7 (more on the user stack), results in x0 and x1 with PSTATE.C
 * clear, or the errno in x0 with PSTATE.C set.  ELR already points past
 * the svc instruction.
 */
static void
arm64_syscall(struct thread *td, struct trapframe *frame)
{
	struct proc *p = td->td_proc;
	struct lwp *lp = td->td_lwp;
	struct sysent *callp;
	struct sysmsg sysmsg;
	union sysunion *argp;
	int sticks;
	int error;
	int narg;
	u_int code;
	const int regcnt __unused = 8;	/* args passed in registers */
#ifdef INVARIANTS
	int crit_count = td->td_critcount;
#endif

	mycpu->gd_cnt.v_syscall++;

	userenter(td, p);	/* lazy raise our priority */

	sticks = (int)td->td_sticks;
	KASSERT(lp->lwp_md.md_regs == frame,
	    ("Frame mismatch %p %p", lp->lwp_md.md_regs, frame));

	code = (u_int)frame->tf_x[8];
	if (code >= p->p_sysent->sv_size)
		code = SYS___nosys;

	/* set by exec_setregs() during this call only (see below) */
	td->td_pcb->pcb_flags &= ~PCB_EXECED;

	/* x0-x7 are consecutive in the frame, in argument order */
	argp = (union sysunion *)&frame->tf_x[0];
	callp = &p->p_sysent->sv_table[code];

	/*
	 * No system call takes more arguments than there are argument
	 * registers (union sysunion holds at most 7), so unlike on x86_64
	 * nothing comes from the user stack.
	 */
	narg = callp->sy_narg;
	KASSERT(narg <= regcnt, ("syscall %u: %d arguments", code, narg));

#ifdef KTRACE
	if (KTRPOINTP(p, td, KTR_SYSCALL))
		ktrsyscall(lp, code, narg, argp);
#endif

	/*
	 * Default return value is 0 (copied to x0).  Double-value returns
	 * use x0 and x1; x1 is left unchanged for system calls which return
	 * only one result.
	 */
	sysmsg.sysmsg_fds[0] = 0;
	sysmsg.sysmsg_fds[1] = frame->tf_x[1];

	/*
	 * The syscall might manipulate the trap frame.  If it does it
	 * will probably return EJUSTRETURN.
	 */
	sysmsg.sysmsg_frame = frame;

	STOPEVENT(p, S_SCE, narg);	/* MP aware */

	error = (*callp->sy_call)(&sysmsg, argp);

	/*
	 * A successful execve(2) has set the registers of the new program
	 * (exec_setregs()), and x0 is its argument pointer, not a return
	 * value.  On x86 the result and argument registers differ, so the
	 * MI code returns 0 here.
	 */
	if (__predict_false(td->td_pcb->pcb_flags & PCB_EXECED)) {
		td->td_pcb->pcb_flags &= ~PCB_EXECED;
		if (error == 0)
			error = EJUSTRETURN;
	}

	if (__predict_true(error == 0)) {
		/*
		 * Reinitialize proc pointer `p' as it may be different
		 * if this is a child returning from fork syscall.
		 */
		p = curproc;
		lp = curthread->td_lwp;
		frame->tf_x[0] = sysmsg.sysmsg_fds[0];
		frame->tf_x[1] = sysmsg.sysmsg_fds[1];
		frame->tf_spsr &= ~PSR_C;
	} else if (error == ERESTART) {
		/* Run the svc again: x8 and the arguments are unchanged */
		frame->tf_elr -= INSN_SIZE;
	} else if (error == EJUSTRETURN) {
		/* do nothing */
	} else if (error == EASYNC) {
		panic("Unexpected EASYNC return value (for now)");
	} else {
		if (p->p_sysent->sv_errsize) {
			if (error >= p->p_sysent->sv_errsize)
				error = -1;	/* XXX */
			else
				error = p->p_sysent->sv_errtbl[error];
		}
		frame->tf_x[0] = error;
		frame->tf_spsr |= PSR_C;
	}

	/*
	 * Handle reschedule and other end-of-syscall issues
	 */
	userret(lp, frame, sticks);

#ifdef KTRACE
	if (KTRPOINTP(p, td, KTR_SYSRET))
		ktrsysret(lp, code, error, sysmsg.sysmsg_result);
#endif

	STOPEVENT(p, S_SCX, code);

	userexit(lp);
#ifdef INVARIANTS
	KASSERT(crit_count == td->td_critcount,
	    ("syscall: critical section count mismatch! %d/%d in %s sysno=%d",
	    crit_count, td->td_critcount, td->td_comm, code));
	KASSERT(&td->td_toks_base == td->td_toks_stop,
	    ("syscall: %ld extra tokens held after trap! syscall %p",
	    td->td_toks_stop - &td->td_toks_base, callp->sy_call));
#endif
}

/*
 * syscall(2)/__syscall(2): the system call number is the first argument,
 * x0, and its arguments follow in x1-x7.  From pc64's trap.c.  At most
 * seven arguments are possible this way, which is enough for every
 * system call.
 */
int
sys_xsyscall(struct sysmsg *sysmsg, const struct nosys_args *uap __unused)
{
	struct trapframe *frame;
	struct sysent *callp;
	union sysunion *argp;
	struct thread *td;
	struct proc *p;
	u_int code;
	int error;
	int narg;

	td = curthread;
	p = td->td_proc;
	frame = sysmsg->sysmsg_frame;
	code = (u_int)frame->tf_x[0];
	if (code >= p->p_sysent->sv_size)
		code = SYS___nosys;
	argp = (union sysunion *)&frame->tf_x[1];
	callp = &p->p_sysent->sv_table[code];
	narg = callp->sy_narg;
	if (__predict_false(narg > 7))
		return (EINVAL);

#ifdef KTRACE
	if (KTRPOINTP(p, td, KTR_SYSCALL))
		ktrsyscall(td->td_lwp, code, narg, argp);
#endif

	error = (*callp->sy_call)(sysmsg, argp);

#ifdef KTRACE
	if (KTRPOINTP(p, td, KTR_SYSRET)) {
		register_t rval;

		rval = (callp->sy_rsize <= 4) ? sysmsg->sysmsg_result :
						sysmsg->sysmsg_lresult;
		ktrsysret(td->td_lwp, code, error, rval);
	}
#endif

	return error;
}

/*
 * ASTs pending on the way back to user mode (from exception.S, with
 * interrupts enabled): rescheduling, signals, profiling ticks.  This is
 * pc64's T_ASTFLT trap.
 */
void
arm64_ast(struct trapframe *frame)
{
	globaldata_t gd = mycpu;
	struct thread *td = gd->gd_curthread;
	struct lwp *lp = td->td_lwp;
	struct proc *p = td->td_proc;
	int sticks;

	atomic_clear_int(&gd->gd_reqflags, RQF_AST_SIGNAL);
	userenter(td, p);
	sticks = (int)td->td_sticks;
	gd->gd_cnt.v_soft++;
	if (gd->gd_reqflags & RQF_AST_OWEUPC) {
		atomic_clear_int(&gd->gd_reqflags, RQF_AST_OWEUPC);
		addupc_task(p, p->p_prof.pr_addr, p->p_prof.pr_ticks);
	}
	userret(lp, frame, sticks);
	userexit(lp);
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
 * First return to user mode of a new lwp (fork, lwp_create).
 */
void
generic_lwp_return(struct lwp *lp, struct trapframe *frame)
{
	struct proc *p = lp->lwp_proc;

	/*
	 * Check for exit-race.  If one lwp exits the process concurrent with
	 * another lwp creating a new thread, the two operations may cross
	 * each other resulting in the newly-created lwp not receiving a
	 * KILL signal.
	 */
	if (p->p_flags & P_WEXIT) {
		lwpsignal(p, lp, SIGKILL);
	}

	/*
	 * Newly forked processes are given a kernel priority.  We have to
	 * adjust the priority to a normal user priority and fake entry
	 * into the kernel (call userenter()) to install a passive release
	 * function just in case userret() decides to stop the process.  This
	 * can occur when ^Z races a fork.  If we do not install the passive
	 * release function the current process designation will not be
	 * released when the thread goes to sleep.
	 */
	lwkt_setpri_self(TDPRI_USER_NORM);
	userenter(lp->lwp_thread, p);
	userret(lp, frame, 0);
	lp->lwp_flags |= LWP_PASSIVE_ACQ;
	userexit(lp);
	lp->lwp_flags &= ~LWP_PASSIVE_ACQ;
}
