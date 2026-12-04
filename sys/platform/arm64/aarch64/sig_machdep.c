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
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE
 * COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT
 * OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*
 * User register state of arm64 lwps: signal delivery (sendsig() and
 * sigreturn(2)) and the register sets of ptrace(2), procfs and core
 * dumps.  The logic follows pc64's machdep.c; the context layouts are
 * FreeBSD/arm64's (<machine/ucontext.h>, <machine/reg.h>).
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/proc.h>
#include <sys/exec.h>
#include <sys/ptrace.h>
#include <sys/reg.h>
#include <sys/signalvar.h>
#include <sys/sysent.h>
#include <sys/sysmsg.h>
#include <sys/ucontext.h>

#include <sys/thread2.h>

#include <machine/armreg.h>
#include <machine/frame.h>
#include <machine/md_var.h>
#include <machine/pcb.h>
#include <machine/sigframe.h>

/* struct sigcontext must match the start of a ucontext_t */
CTASSERT(offsetof(struct sigcontext, sc_onstack) ==
    offsetof(ucontext_t, uc_mcontext.mc_onstack));
CTASSERT(offsetof(struct sigcontext, sc_x) ==
    offsetof(ucontext_t, uc_mcontext.mc_gpregs.gp_x));
CTASSERT(offsetof(struct sigcontext, sc_q) ==
    offsetof(ucontext_t, uc_mcontext.mc_fpregs.fp_q));
CTASSERT(offsetof(struct sigcontext, sc_len) ==
    offsetof(ucontext_t, uc_mcontext.mc_len));

/*
 * A user context may only return to AArch64 EL0 with no exceptions
 * masked.  Single step and illegal execution state are never taken
 * from it.
 */
#define	SPSR_USER_DROP	(PSR_SS | PSR_IL)

static int
spsr_user_ok(uint64_t spsr)
{
	return ((spsr & PSR_M_MASK) == PSR_M_EL0t &&
	    (spsr & PSR_AARCH32) == 0 &&
	    (spsr & PSR_DAIF) == 0);
}

/*
 * The FP/SIMD state of an lwp is live in the registers while it is the
 * current thread, and in its pcb while it is switched out.
 */
static void
get_fpstate(struct lwp *lp, struct pcb_fpu *fpu)
{
	if (lp->lwp_thread == curthread)
		fpu_save(fpu);
	else
		*fpu = lp->lwp_thread->td_pcb->pcb_fpu;
}

static void
set_fpstate(struct lwp *lp, struct pcb_fpu *fpu)
{
	if (lp->lwp_thread == curthread)
		fpu_restore(fpu);
	else
		lp->lwp_thread->td_pcb->pcb_fpu = *fpu;
}

static void
get_mcontext(struct lwp *lp, mcontext_t *mc)
{
	struct trapframe *tf = lp->lwp_md.md_regs;
	struct pcb_fpu fpu;

	bcopy(tf->tf_x, mc->mc_gpregs.gp_x, sizeof(tf->tf_x));
	mc->mc_gpregs.gp_lr = tf->tf_lr;
	mc->mc_gpregs.gp_sp = tf->tf_sp;
	mc->mc_gpregs.gp_elr = tf->tf_elr;
	mc->mc_gpregs.gp_spsr = tf->tf_spsr;

	get_fpstate(lp, &fpu);
	bcopy(fpu.fp_q, mc->mc_fpregs.fp_q, sizeof(fpu.fp_q));
	mc->mc_fpregs.fp_sr = fpu.fp_fpsr;
	mc->mc_fpregs.fp_cr = fpu.fp_fpcr;
	mc->mc_flags = _MC_FP_VALID;
	mc->mc_len = sizeof(*mc);
}

static int
set_mcontext(struct lwp *lp, const mcontext_t *mc)
{
	struct trapframe *tf = lp->lwp_md.md_regs;
	struct pcb_fpu fpu;

	if (!spsr_user_ok(mc->mc_gpregs.gp_spsr))
		return (EINVAL);

	bcopy(mc->mc_gpregs.gp_x, tf->tf_x, sizeof(tf->tf_x));
	tf->tf_lr = mc->mc_gpregs.gp_lr;
	tf->tf_sp = mc->mc_gpregs.gp_sp;
	tf->tf_elr = mc->mc_gpregs.gp_elr;
	tf->tf_spsr = mc->mc_gpregs.gp_spsr & ~SPSR_USER_DROP;

	if (mc->mc_flags & _MC_FP_VALID) {
		bcopy(mc->mc_fpregs.fp_q, fpu.fp_q, sizeof(fpu.fp_q));
		fpu.fp_fpsr = mc->mc_fpregs.fp_sr;
		fpu.fp_fpcr = mc->mc_fpregs.fp_cr;
		fpu.fp_pad = 0;
		set_fpstate(lp, &fpu);
	}
	return (0);
}

/*
 * Deliver a signal: save the user context in a struct sigframe on the
 * user stack (or the alternate signal stack) and enter the trampoline,
 * which calls the handler.
 */
void
sendsig(sig_t catcher, int sig, sigset_t *mask, u_long code)
{
	struct lwp *lp = curthread->td_lwp;
	struct proc *p = lp->lwp_proc;
	struct trapframe *regs = lp->lwp_md.md_regs;
	struct sigacts *psp = p->p_sigacts;
	struct sigframe sf, *sfp;
	register_t addr;
	int oonstack;
	char *sp;

	oonstack = (lp->lwp_sigstk.ss_flags & SS_ONSTACK) ? 1 : 0;

	/* Save user context */
	bzero(&sf, sizeof(struct sigframe));
	sf.sf_uc.uc_sigmask = *mask;
	sf.sf_uc.uc_stack = lp->lwp_sigstk;
	sf.sf_uc.uc_mcontext.mc_onstack = oonstack;
	get_mcontext(lp, &sf.sf_uc.uc_mcontext);

	/* Allocate and validate space for the signal handler context. */
	if ((lp->lwp_flags & LWP_ALTSTACK) != 0 && !oonstack &&
	    SIGISMEMBER(psp->ps_sigonstack, sig)) {
		sp = (char *)lp->lwp_sigstk.ss_sp + lp->lwp_sigstk.ss_size -
		    sizeof(struct sigframe);
		lp->lwp_sigstk.ss_flags |= SS_ONSTACK;
	} else {
		sp = (char *)regs->tf_sp - sizeof(struct sigframe);
	}
	sfp = (struct sigframe *)((intptr_t)sp & ~(intptr_t)0xF);

	/* Translate the signal if appropriate */
	if (p->p_sysent->sv_sigtbl) {
		if (sig <= p->p_sysent->sv_sigsize)
			sig = p->p_sysent->sv_sigtbl[_SIG_IDX(sig)];
	}

	/*
	 * The faulting address for signals raised by a fault or trap:
	 * do_el0_sync() leaves it in tf_far.
	 */
	switch (sig) {
	case SIGSEGV:
	case SIGBUS:
	case SIGILL:
	case SIGFPE:
	case SIGTRAP:
		addr = regs->tf_far;
		break;
	default:
		addr = 0;
		break;
	}

	/*
	 * Arguments of the handler: x0-x3.
	 */
	regs->tf_x[0] = sig;
	regs->tf_x[2] = (register_t)&sfp->sf_uc;
	regs->tf_x[3] = addr;

	if (SIGISMEMBER(psp->ps_siginfo, sig)) {
		/*
		 * Signal handler installed with SA_SIGINFO.
		 *
		 * action(signo, siginfo, ucontext)
		 */
		regs->tf_x[1] = (register_t)&sfp->sf_si;

		sf.sf_si.si_signo = sig;
		sf.sf_si.si_pid = psp->ps_frominfo[sig].pid;
		sf.sf_si.si_uid = psp->ps_frominfo[sig].uid;
		sf.sf_si.si_code = code;
		sf.sf_si.si_addr = (void *)addr;
	} else {
		/*
		 * Old style arguments.
		 *
		 * handler(signo, code, [uc], addr)
		 */
		regs->tf_x[1] = (register_t)code;
	}

	/*
	 * Copy the sigframe out to the user's stack.
	 */
	if (copyout(&sf, sfp, sizeof(struct sigframe)) != 0) {
		/*
		 * Something is wrong with the stack pointer.
		 * ...Kill the process.
		 */
		sigexit(lp, SIGILL);
	}

	/*
	 * Enter the trampoline (sigcode) with the handler in x8 and sp at
	 * the frame.  The handler starts with default FP controls.
	 */
	regs->tf_x[8] = (register_t)catcher;
	regs->tf_sp = (register_t)sfp;
	regs->tf_elr = trunc_page64(PS_STRINGS - *(p->p_sysent->sv_szsigcode));
	regs->tf_elr -= SZSIGCODE_EXTRA_BYTES;
	regs->tf_spsr &= ~SPSR_USER_DROP;
	__asm __volatile("msr fpcr, xzr");
}

/*
 * sigreturn(ucontext_t *sigcntxp)
 *
 * Restore the context saved by sendsig(), or built by the user (libc's
 * setcontext()), with the signal mask and stack state.  The context
 * must not give the user more privilege: see spsr_user_ok().
 */
int
sys_sigreturn(struct sysmsg *sysmsg __unused,
    const struct sigreturn_args *uap)
{
	struct lwp *lp = curthread->td_lwp;
	ucontext_t uc;
	int error;

	/*
	 * Copy the context in first, so that userland cannot change it
	 * while we look at it.
	 */
	error = copyin(uap->sigcntxp, &uc, sizeof(uc));
	if (error)
		return (error);

	crit_enter();
	error = set_mcontext(lp, &uc.uc_mcontext);
	if (error) {
		crit_exit();
		return (error);
	}

	if (uc.uc_mcontext.mc_onstack & 1)
		lp->lwp_sigstk.ss_flags |= SS_ONSTACK;
	else
		lp->lwp_sigstk.ss_flags &= ~SS_ONSTACK;

	lp->lwp_sigmask = uc.uc_sigmask;
	SIG_CANTMASK(lp->lwp_sigmask);
	crit_exit();

	return (EJUSTRETURN);
}

/*
 * Register sets for ptrace(2), procfs and core dumps.
 */
int
fill_regs(struct lwp *lp, struct reg *regs)
{
	struct trapframe *tf = lp->lwp_md.md_regs;

	if (tf == NULL)
		return (EINVAL);
	bcopy(tf->tf_x, regs->x, sizeof(regs->x));
	regs->lr = tf->tf_lr;
	regs->sp = tf->tf_sp;
	regs->elr = tf->tf_elr;
	regs->spsr = tf->tf_spsr;
	return (0);
}

int
set_regs(struct lwp *lp, struct reg *regs)
{
	struct trapframe *tf = lp->lwp_md.md_regs;

	if (tf == NULL)
		return (EINVAL);
	if (!spsr_user_ok(regs->spsr))
		return (EINVAL);
	bcopy(regs->x, tf->tf_x, sizeof(tf->tf_x));
	tf->tf_lr = regs->lr;
	tf->tf_sp = regs->sp;
	tf->tf_elr = regs->elr;
	tf->tf_spsr = regs->spsr & ~SPSR_USER_DROP;
	return (0);
}

int
fill_fpregs(struct lwp *lp, struct fpreg *fpregs)
{
	struct pcb_fpu fpu;

	get_fpstate(lp, &fpu);
	bcopy(fpu.fp_q, fpregs->fp_q, sizeof(fpregs->fp_q));
	fpregs->fp_sr = fpu.fp_fpsr;
	fpregs->fp_cr = fpu.fp_fpcr;
	return (0);
}

int
set_fpregs(struct lwp *lp, struct fpreg *fpregs)
{
	struct pcb_fpu fpu;

	bcopy(fpregs->fp_q, fpu.fp_q, sizeof(fpu.fp_q));
	fpu.fp_fpsr = fpregs->fp_sr;
	fpu.fp_fpcr = fpregs->fp_cr;
	fpu.fp_pad = 0;
	set_fpstate(lp, &fpu);
	return (0);
}

int
ptrace_set_pc(struct lwp *lp, unsigned long addr)
{
	lp->lwp_md.md_regs->tf_elr = addr;
	return (0);
}
