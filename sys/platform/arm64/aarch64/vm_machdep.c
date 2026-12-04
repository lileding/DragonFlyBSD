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
 * Machine dependent parts of creating and tearing down lwps on arm64,
 * after the pc64 versions.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/thread.h>
#include <sys/thread2.h>
#include <sys/unistd.h>

#include <vm/vm.h>
#include <vm/pmap.h>
#include <vm/vm_map.h>

#include <machine/cpu.h>
#include <machine/frame.h>
#include <machine/md_var.h>
#include <machine/pcb.h>

/*
 * Finish a new lwp lp2, forked from lp1, so that it can be switched to.
 *
 * Its kernel stack gets a copy of lp1's trap frame below the pcb, to
 * return to user mode as lp1 does from fork(), and below that the LWKT
 * restore function, cpu_heavy_restore.  That restores the pcb set up
 * here, which "returns" into fork_trampoline with fork_return(lp2,
 * frame) as the function to call.
 */
void
cpu_fork(struct lwp *lp1, struct lwp *lp2, int flags)
{
	struct pcb *pcb1;
	struct pcb *pcb2;
	struct pmap *pmap2;

	/* A new thread in the same lwp: nothing machine dependent to share */
	if ((flags & RFPROC) == 0)
		return;

	pcb1 = lp1->lwp_thread->td_pcb;
	pcb2 = lp2->lwp_thread->td_pcb;
	bcopy(pcb1, pcb2, sizeof(*pcb2));

	/*
	 * The parent is running: its FP/SIMD registers and TLS register
	 * are live, not in its pcb (user code may also have written
	 * TPIDR_EL0 itself).  The child starts with copies.
	 */
	if (lp1->lwp_thread == curthread) {
		fpu_save(&pcb2->pcb_fpu);
		__asm __volatile("mrs %0, tpidr_el0"
		    : "=r" (pcb2->pcb_tpidr_el0));
	}

	lp2->lwp_md.md_regs = (struct trapframe *)pcb2 - 1;
	bcopy(lp1->lwp_md.md_regs, lp2->lwp_md.md_regs,
	    sizeof(*lp2->lwp_md.md_regs));

	pmap2 = vmspace_pmap(lp2->lwp_proc->p_vmspace);
	pcb2->pcb_ttbr0 = pmap2->pm_l0_paddr;

	pcb2->pcb_x19 = (register_t)fork_return;	/* func */
	pcb2->pcb_x20 = (register_t)lp2;		/* arg */
	pcb2->pcb_x29 = 0;
	pcb2->pcb_lr = (register_t)fork_trampoline;
	pcb2->pcb_sp = (register_t)lp2->lwp_md.md_regs;
	pcb2->pcb_onfault = 0;

	lp2->lwp_thread->td_sp = (char *)lp2->lwp_md.md_regs - 16;
	*(void **)lp2->lwp_thread->td_sp = (void *)cpu_heavy_restore;

	bcopy(&lp1->lwp_thread->td_tls, &lp2->lwp_thread->td_tls,
	    sizeof(lp2->lwp_thread->td_tls));
}

/*
 * Have the new lwp run func(arg, frame) in kernel mode before going to
 * user mode, instead of fork_return().  init uses start_init().
 */
void
cpu_set_fork_handler(struct lwp *lp, void (*func)(void *, struct trapframe *),
    void *arg)
{
	lp->lwp_thread->td_pcb->pcb_x19 = (register_t)func;
	lp->lwp_thread->td_pcb->pcb_x20 = (register_t)arg;
}

/*
 * The current lwp is exiting: take its thread off the cpu for good.
 */
void
cpu_lwp_exit(void)
{
	struct thread *td = curthread;

	td->td_gd->gd_cnt.v_swtch++;

	crit_enter_quick(td);
	if (td->td_flags & TDF_TSLEEPQ)
		tsleep_remove(td);
	lwkt_deschedule_self(td);
	lwkt_remove_tdallq(td);
	cpu_thread_exit();
}

/*
 * Terminate the current thread.  cpu_exit_switch() switches away without
 * saving anything and gets off the thread's address space.
 */
void
cpu_thread_exit(void)
{
	curthread->td_switch = cpu_exit_switch;
	curthread->td_flags |= TDF_EXITING;
	lwkt_switch();
	panic("cpu_thread_exit: lwkt_switch() unexpectedly returned");
}
