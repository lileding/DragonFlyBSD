/*
 * Copyright (c) 2026 DragonFly BSD Compat Project.
 * All rights reserved.
 *
 * Loadable Syscall User Dispatch (SUD) kernel module for DragonFly BSD x86_64.
 * Redirects syscalls originating from configured guest RIP ranges back to a
 * userspace handler without adding Linux ABI logic to the kernel.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/module.h>
#include <sys/conf.h>
#include <sys/device.h>
#include <sys/malloc.h>
#include <sys/lock.h>
#include <sys/queue.h>
#include <sys/proc.h>
#include <sys/thread.h>
#include <sys/sysent.h>
#include <sys/sysmsg.h>
#include <sys/syscall.h>
#include <sys/sysproto.h>
#include <sys/sud.h>
#include <sys/tls.h>
#include <sys/exec.h>
#include <sys/signalvar.h>
#include <sys/unistd.h>
#include <vm/vm.h>
#include <machine/pmap.h>
#include <machine/vmparam.h>

#include <machine/frame.h>
#include <machine/pcb.h>
#include <machine/psl.h>
#include <machine/thread.h>

#define SUD_SV_SIZE	560	/* > SYS_MAXSYSCALL (556) and Linux x86_64 nr */

struct sud_lwp {
	LIST_ENTRY(sud_lwp)		link;
	struct lwp			*lwp;
	int				has_tcfg;
	uint64_t			host_stack;
	struct sud_thread_config	tcfg;
};

LIST_HEAD(sud_lwp_head, sud_lwp);

struct sud_proc {
	LIST_ENTRY(sud_proc)	link;
	struct proc		*proc;
	struct sysentvec	*orig_sysent;
	int			has_proc_cfg;
	int			nlwps;
	struct sud_lwp_head	lwps;
	struct sud_config	cfg;
};

static MALLOC_DEFINE(M_SUD, "sud", "Syscall User Dispatch state");

static struct lock sud_lock = LOCK_INITIALIZER("sud", 0, 0);
static LIST_HEAD(, sud_proc) sud_proc_list = LIST_HEAD_INITIALIZER(sud_proc_list);
static int sud_active_procs = 0;

static struct sysent sud_sysent_table[SUD_SV_SIZE];
static struct sysentvec sud_sysvec;
static int sud_sysvec_inited = 0;
static cdev_t sud_dev = NULL;

static d_open_t sud_open;
static d_close_t sud_close;
static d_ioctl_t sud_ioctl;

static struct dev_ops sud_cdevsw = {
	.head = { .name = "sud", .flags = D_MPSAFE },
	.d_open = sud_open,
	.d_close = sud_close,
	.d_ioctl = sud_ioctl,
};

static struct sud_proc *
sud_find_locked(struct proc *p)
{
	struct sud_proc *sp;

	LIST_FOREACH(sp, &sud_proc_list, link) {
		if (sp->proc == p)
			return (sp);
	}
	return (NULL);
}

static struct sud_lwp *
sud_lwp_find_locked(struct sud_proc *sp, struct lwp *lp)
{
	struct sud_lwp *sl;

	LIST_FOREACH(sl, &sp->lwps, link) {
		if (sl->lwp == lp)
			return (sl);
	}
	return (NULL);
}

static void
sud_detach_all_lwps_locked(struct sud_proc *sp, struct sud_lwp_head *out)
{
	struct sud_lwp *sl;

	LIST_INIT(out);
	while ((sl = LIST_FIRST(&sp->lwps)) != NULL) {
		LIST_REMOVE(sl, link);
		LIST_INSERT_HEAD(out, sl, link);
	}
	sp->nlwps = 0;
}

static void
sud_free_lwps(struct sud_lwp_head *head)
{
	struct sud_lwp *sl;

	while ((sl = LIST_FIRST(head)) != NULL) {
		LIST_REMOVE(sl, link);
		kfree(sl, M_SUD);
	}
}

static __inline uintptr_t
sud_get_gsbase(struct thread *td)
{
	return ((uintptr_t)td->td_tls.info[1].base);
}

static void
sud_cleanup_exec(struct proc *p)
{
	struct sud_proc *sp;
	struct sud_lwp_head dead_lwps;

	LIST_INIT(&dead_lwps);
	lockmgr(&sud_lock, LK_EXCLUSIVE);
	sp = sud_find_locked(p);
	if (sp != NULL) {
		sud_detach_all_lwps_locked(sp, &dead_lwps);
		if (p->p_sysent == &sud_sysvec)
			__atomic_store_n(&p->p_sysent, sp->orig_sysent,
			    __ATOMIC_RELEASE);
		LIST_REMOVE(sp, link);
		sud_active_procs--;
	}
	lockmgr(&sud_lock, LK_RELEASE);

	sud_free_lwps(&dead_lwps);
	if (sp != NULL)
		kfree(sp, M_SUD);
}

static int
sud_remove_lwp(struct proc *p, struct lwp *lp)
{
	struct sud_proc *sp;
	struct sud_proc *dead_sp = NULL;
	struct sud_lwp *sl = NULL;

	lockmgr(&sud_lock, LK_EXCLUSIVE);
	sp = sud_find_locked(p);
	if (sp != NULL && sp->nlwps > 0) {
		sl = sud_lwp_find_locked(sp, lp);
		if (sl != NULL) {
			LIST_REMOVE(sl, link);
			sp->nlwps--;
			if (!sp->has_proc_cfg && sp->nlwps == 0) {
				if (p->p_sysent == &sud_sysvec)
					__atomic_store_n(&p->p_sysent,
					    sp->orig_sysent, __ATOMIC_RELEASE);
				LIST_REMOVE(sp, link);
				sud_active_procs--;
				dead_sp = sp;
			}
		}
	}
	lockmgr(&sud_lock, LK_RELEASE);

	if (sl == NULL)
		return (ENOENT);
	kfree(sl, M_SUD);
	if (dead_sp != NULL)
		kfree(dead_sp, M_SUD);
	return (0);
}

static int
sud_check_ranges(uint64_t rip, const struct sud_range *ranges,
    u_int nranges, int exclude)
{
	int in_range = 0;
	u_int i;

	for (i = 0; i < nranges && i < SUD_MAX_RANGES; i++) {
		if (rip >= ranges[i].start && rip < ranges[i].end) {
			in_range = 1;
			break;
		}
	}
	if (exclude) {
		uint64_t sigcode_lo = trunc_page64(
		    (uint64_t)PS_STRINGS - 65536ULL);
		if (rip >= sigcode_lo)
			in_range = 1;
		return (!in_range);
	}
	return (in_range);
}

static int
sud_dispatch_trampoline(struct trapframe *frame, uint64_t handler_rip,
    uint64_t host_rsp, int set_gs_selector, uintptr_t gsbase,
    uint64_t selector_offset)
{
	if (host_rsp == 0)
		return (EFAULT);

	uint64_t dst = (host_rsp - sizeof(struct sud_uframe)) & ~(uint64_t)15;
	struct sud_uframe uf;

	uf.rax = (uint64_t)frame->tf_rax;
	uf.rdi = (uint64_t)frame->tf_rdi;
	uf.rsi = (uint64_t)frame->tf_rsi;
	uf.rdx = (uint64_t)frame->tf_rdx;
	uf.r10 = (uint64_t)frame->tf_rcx; /* Xfast_syscall saved %r10 in tf_rcx */
	uf.r8  = (uint64_t)frame->tf_r8;
	uf.r9  = (uint64_t)frame->tf_r9;
	uf.rip = (uint64_t)frame->tf_rip;
	uf.rsp = (uint64_t)frame->tf_rsp;
	uf.rflags = (uint64_t)frame->tf_rflags;
	uf.rbx = (uint64_t)frame->tf_rbx;
	uf.rbp = (uint64_t)frame->tf_rbp;
	uf.r12 = (uint64_t)frame->tf_r12;
	uf.r13 = (uint64_t)frame->tf_r13;
	uf.r14 = (uint64_t)frame->tf_r14;
	uf.r15 = (uint64_t)frame->tf_r15;

	if (copyout(&uf, (void *)(uintptr_t)dst, sizeof(uf)) != 0)
		return (EFAULT);

	if (set_gs_selector && gsbase != 0) {
		uint8_t one = 1;
		if (copyout(&one, (void *)(uintptr_t)(
		    (uint64_t)gsbase + selector_offset),
		    sizeof(one)) != 0)
			return (EFAULT);
	}

	frame->tf_rip = (register_t)handler_rip;
	frame->tf_rsp = (register_t)dst;
	frame->tf_rdi = (register_t)dst;
	frame->tf_rflags &= ~PSL_D;

	return (EJUSTRETURN);
}

static int
sud_try_dispatch(struct trapframe *frame, struct thread *td, struct proc *p,
    int *found_out, int *has_lwp_out)
{
	struct sud_proc *sp;
	struct sud_lwp *sl;
	union {
		struct sud_config		cfg;
		struct sud_thread_config	tcfg;
	} u;
	int found = 0;
	int has_proc_cfg = 0;
	int has_thread_cfg = 0;
	int has_lwp = 0;
	uint64_t lwp_stack = 0;
	int dispatch = 0;

	lockmgr(&sud_lock, LK_SHARED);
	sp = sud_find_locked(p);
	if (sp != NULL) {
		found = 1;
		if (sp->nlwps > 0) {
			sl = sud_lwp_find_locked(sp, td->td_lwp);
			if (sl != NULL) {
				has_lwp = 1;
				lwp_stack = sl->host_stack;
				if (sl->has_tcfg) {
					u.tcfg = sl->tcfg;
					has_thread_cfg = 1;
				}
			}
		}
		if (!has_thread_cfg && sp->has_proc_cfg) {
			u.cfg = sp->cfg;
			has_proc_cfg = 1;
		}
	}
	lockmgr(&sud_lock, LK_RELEASE);

	*found_out = found;
	*has_lwp_out = has_lwp;

	if (has_thread_cfg) {
		uint64_t rip = (uint64_t)frame->tf_rip;
		int excl = (u.tcfg.flags & SUD_TFLAG_EXCLUDE_RANGES) != 0;

		dispatch = sud_check_ranges(rip, u.tcfg.ranges,
		    u.tcfg.nranges, excl);
		if (dispatch && (u.tcfg.flags & SUD_TFLAG_SELECTOR_PTR)) {
			uint8_t sel = 0;
			if (copyin((const void *)(uintptr_t)u.tcfg.selector_addr,
			    &sel, sizeof(sel)) != 0) {
				sigexit(td->td_lwp, SIGSYS);
			}
			if (sel == SUD_SELECTOR_ALLOW) {
				dispatch = 0;
			} else if (sel != SUD_SELECTOR_BLOCK) {
				sigexit(td->td_lwp, SIGSYS);
			}
		}
		if (dispatch) {
			if (u.tcfg.flags & SUD_TFLAG_DELIVER_SIGSYS) {
				/*
				 * Restore hardware syscall register state for
				 * Wine / Linux-style SIGSYS handlers.
				 */
				frame->tf_r10 = frame->tf_rcx;
				frame->tf_rcx = frame->tf_rip;
				frame->tf_r11 = frame->tf_rflags;
				frame->tf_addr = frame->tf_rip;
				trapsignal(td->td_lwp, SIGSYS,
				    SUD_SI_USER_DISPATCH);
				return (EJUSTRETURN);
			}
			return (sud_dispatch_trampoline(frame,
			    u.tcfg.handler_rip, u.tcfg.fallback_stack,
			    0, 0, 0));
		}
	} else if (has_proc_cfg) {
		uint64_t rip = (uint64_t)frame->tf_rip;
		int excl = (u.cfg.flags & SUD_FLAG_EXCLUDE_RANGES) != 0;

		dispatch = sud_check_ranges(rip, u.cfg.ranges,
		    u.cfg.nranges, excl);
		if (u.cfg.flags & SUD_FLAG_PER_LWP_STACK) {
			if (dispatch) {
				uint64_t host_rsp = (lwp_stack != 0) ?
				    lwp_stack : u.cfg.fallback_stack;
				return (sud_dispatch_trampoline(frame,
				    u.cfg.handler_rip, host_rsp, 0, 0, 0));
			}
			return (0);
		}
		if (dispatch && (u.cfg.flags & SUD_FLAG_CHECK_GS_SELECTOR)) {
			uintptr_t gsbase = sud_get_gsbase(td);
			if (gsbase != 0) {
				uint8_t sel = 0;
				if (copyin((const void *)(uintptr_t)(
				    (uint64_t)gsbase + u.cfg.selector_offset),
				    &sel, sizeof(sel)) == 0 && sel != 0) {
					dispatch = 0;
				}
			}
		}
		if (dispatch) {
			uint64_t host_rsp = 0;
			uintptr_t gsbase = sud_get_gsbase(td);
			if (gsbase != 0) {
				if (copyin((const void *)(uintptr_t)(
				    (uint64_t)gsbase + u.cfg.stack_offset),
				    &host_rsp, sizeof(host_rsp)) != 0)
					return (EFAULT);
			} else {
				host_rsp = u.cfg.fallback_stack;
			}
			return (sud_dispatch_trampoline(frame,
			    u.cfg.handler_rip, host_rsp,
			    (u.cfg.flags & SUD_FLAG_CHECK_GS_SELECTOR) != 0,
			    gsbase, u.cfg.selector_offset));
		}
	}

	return (0);
}

static int
sud_dispatch_syscall(struct sysmsg *sysmsg, const void *argp __unused)
{
	struct thread *td = curthread;
	struct proc *p = td->td_proc;
	struct trapframe *frame = sysmsg->sysmsg_frame;
	int found = 0;
	int has_lwp = 0;
	int error;
	u_int i;

	error = sud_try_dispatch(frame, td, p, &found, &has_lwp);
	if (error != 0)
		return (error);

	u_int code = (u_int)frame->tf_rax;
	const struct sysent *real_callp;
	const void *real_argp;
	u_int regcnt;

	/*
	 * Handle indirect syscalls (SYS_syscall / SYS___syscall, used by
	 * DragonFly libc mmap/lseek/pread/pwrite) directly against sysent[]
	 * instead of calling sys_xsyscall(), which re-dispatches through
	 * p->p_sysent->sv_table[] and would recurse infinitely into SUD.
	 */
	if (__predict_false(code == SYS_syscall || code == SYS___syscall)) {
		code = (u_int)frame->tf_rdi;
		if (code == SYS_syscall || code == SYS___syscall)
			return (ENOSYS);
		real_argp = (const void *)(&frame->tf_rdi + 1);
		regcnt = 5;
	} else {
		real_argp = (const void *)&frame->tf_rdi;
		regcnt = 6;
	}

	if (code >= (u_int)SYS_MAXSYSCALL)
		return (ENOSYS);

	if (has_lwp && code == SYS_extexit &&
	    (((int)*(const register_t *)real_argp) & EXTEXIT_LWP)) {
		sud_remove_lwp(p, td->td_lwp);
	}

	real_callp = &sysent[code];

	if (__predict_false(real_callp->sy_narg > (int)regcnt)) {
		register_t *argsdst = (register_t *)&sysmsg->extargs;
		caddr_t params;

		const register_t *src = (const register_t *)real_argp;
		for (i = 0; i < regcnt; i++)
			argsdst[i] = src[i];
		params = (caddr_t)frame->tf_rsp + sizeof(register_t);
		error = copyin(params, &argsdst[regcnt],
		    (real_callp->sy_narg - (int)regcnt) * sizeof(register_t));
		if (error != 0)
			return (error);
		real_argp = (const void *)argsdst;
	}
	error = (*real_callp->sy_call)(sysmsg, real_argp);
	if (found && (code == SYS_execve || code == SYS_fexecve) &&
	    (error == 0 || error == EJUSTRETURN)) {
		sud_cleanup_exec(p);
	}
	return (error);
}

static void
sud_init_sysvec_locked(struct sysentvec *tmpl)
{
	int i;

	if (sud_sysvec_inited)
		return;

	sud_sysvec = *tmpl;
	sud_sysvec.sv_size = SUD_SV_SIZE;
	sud_sysvec.sv_table = sud_sysent_table;
	sud_sysvec.sv_errsize = 0;
	sud_sysvec.sv_errtbl = NULL;
	sud_sysvec.sv_name = "DragonFly SUD";

	for (i = 0; i < SUD_SV_SIZE; i++) {
		sud_sysent_table[i].sy_narg = 0;
		sud_sysent_table[i].sy_rsize = 8;
		sud_sysent_table[i].sy_call = sud_dispatch_syscall;
		sud_sysent_table[i].sy_abort = NULL;
	}

	sud_sysvec_inited = 1;
}

static int
sud_enable(struct proc *p, const struct sud_config *cfg)
{
	struct sud_proc *sp, *new_sp;
	u_int i;

	if (cfg->handler_rip == 0 ||
	    cfg->nranges == 0 || cfg->nranges > SUD_MAX_RANGES)
		return (EINVAL);

	for (i = 0; i < cfg->nranges; i++) {
		if (cfg->ranges[i].start >= cfg->ranges[i].end)
			return (EINVAL);
	}

	new_sp = kmalloc(sizeof(*new_sp), M_SUD, M_WAITOK | M_ZERO);

	lockmgr(&sud_lock, LK_EXCLUSIVE);
	if (p->p_sysent != &sud_sysvec)
		sud_init_sysvec_locked(p->p_sysent);

	sp = sud_find_locked(p);
	if (sp != NULL) {
		sp->has_proc_cfg = 1;
		sp->cfg = *cfg;
		lockmgr(&sud_lock, LK_RELEASE);
		kfree(new_sp, M_SUD);
		return (0);
	}

	new_sp->proc = p;
	new_sp->orig_sysent = p->p_sysent;
	new_sp->has_proc_cfg = 1;
	new_sp->nlwps = 0;
	LIST_INIT(&new_sp->lwps);
	new_sp->cfg = *cfg;
	LIST_INSERT_HEAD(&sud_proc_list, new_sp, link);
	sud_active_procs++;
	__atomic_store_n(&p->p_sysent, &sud_sysvec, __ATOMIC_RELEASE);
	lockmgr(&sud_lock, LK_RELEASE);

	return (0);
}

static int
sud_disable(struct proc *p)
{
	struct sud_proc *sp;
	struct sud_lwp_head dead_lwps;

	LIST_INIT(&dead_lwps);
	lockmgr(&sud_lock, LK_EXCLUSIVE);
	sp = sud_find_locked(p);
	if (sp == NULL) {
		lockmgr(&sud_lock, LK_RELEASE);
		return (ENOENT);
	}
	sud_detach_all_lwps_locked(sp, &dead_lwps);
	if (p->p_sysent == &sud_sysvec)
		__atomic_store_n(&p->p_sysent, sp->orig_sysent, __ATOMIC_RELEASE);
	LIST_REMOVE(sp, link);
	sud_active_procs--;
	lockmgr(&sud_lock, LK_RELEASE);

	sud_free_lwps(&dead_lwps);
	kfree(sp, M_SUD);
	return (0);
}

static int
sud_set_thread(struct proc *p, struct lwp *lp,
    const struct sud_thread_config *tcfg)
{
	struct sud_proc *sp, *new_sp;
	struct sud_lwp *sl, *new_sl;
	u_int i;

	if ((tcfg->flags & ~SUD_TFLAG_VALID_MASK) != 0 ||
	    tcfg->nranges > SUD_MAX_RANGES)
		return (EINVAL);
	if (!(tcfg->flags & SUD_TFLAG_DELIVER_SIGSYS) &&
	    (tcfg->handler_rip == 0 || tcfg->fallback_stack == 0))
		return (EINVAL);
	if ((tcfg->flags & SUD_TFLAG_SELECTOR_PTR) && tcfg->selector_addr == 0)
		return (EINVAL);
	for (i = 0; i < tcfg->nranges; i++) {
		if (tcfg->ranges[i].start >= tcfg->ranges[i].end)
			return (EINVAL);
	}

	new_sp = kmalloc(sizeof(*new_sp), M_SUD, M_WAITOK | M_ZERO);
	new_sl = kmalloc(sizeof(*new_sl), M_SUD, M_WAITOK | M_ZERO);

	lockmgr(&sud_lock, LK_EXCLUSIVE);
	if (p->p_sysent != &sud_sysvec)
		sud_init_sysvec_locked(p->p_sysent);

	sp = sud_find_locked(p);
	if (sp == NULL) {
		new_sp->proc = p;
		new_sp->orig_sysent = p->p_sysent;
		new_sp->has_proc_cfg = 0;
		new_sp->nlwps = 0;
		LIST_INIT(&new_sp->lwps);
		LIST_INSERT_HEAD(&sud_proc_list, new_sp, link);
		sud_active_procs++;
		__atomic_store_n(&p->p_sysent, &sud_sysvec, __ATOMIC_RELEASE);
		sp = new_sp;
		new_sp = NULL;
	}

	sl = sud_lwp_find_locked(sp, lp);
	if (sl != NULL) {
		sl->has_tcfg = 1;
		sl->tcfg = *tcfg;
	} else {
		new_sl->lwp = lp;
		new_sl->has_tcfg = 1;
		new_sl->tcfg = *tcfg;
		LIST_INSERT_HEAD(&sp->lwps, new_sl, link);
		sp->nlwps++;
		new_sl = NULL;
	}
	lockmgr(&sud_lock, LK_RELEASE);

	if (new_sp != NULL)
		kfree(new_sp, M_SUD);
	if (new_sl != NULL)
		kfree(new_sl, M_SUD);
	return (0);
}

static int
sud_clear_thread(struct proc *p, struct lwp *lp)
{
	struct sud_proc *sp;
	struct sud_proc *dead_sp = NULL;
	struct sud_lwp *sl = NULL;
	struct sud_lwp *dead_sl = NULL;

	lockmgr(&sud_lock, LK_EXCLUSIVE);
	sp = sud_find_locked(p);
	if (sp != NULL && sp->nlwps > 0)
		sl = sud_lwp_find_locked(sp, lp);
	if (sp == NULL || sl == NULL || !sl->has_tcfg) {
		lockmgr(&sud_lock, LK_RELEASE);
		return (ENOENT);
	}
	sl->has_tcfg = 0;
	if (sl->host_stack == 0) {
		LIST_REMOVE(sl, link);
		sp->nlwps--;
		dead_sl = sl;
		if (!sp->has_proc_cfg && sp->nlwps == 0) {
			if (p->p_sysent == &sud_sysvec)
				__atomic_store_n(&p->p_sysent,
				    sp->orig_sysent, __ATOMIC_RELEASE);
			LIST_REMOVE(sp, link);
			sud_active_procs--;
			dead_sp = sp;
		}
	}
	lockmgr(&sud_lock, LK_RELEASE);

	if (dead_sl != NULL)
		kfree(dead_sl, M_SUD);
	if (dead_sp != NULL)
		kfree(dead_sp, M_SUD);
	return (0);
}

static int
sud_set_stack(struct proc *p, struct lwp *lp, uint64_t stack_top)
{
	struct sud_proc *sp;
	struct sud_proc *dead_sp = NULL;
	struct sud_lwp *sl, *new_sl;
	struct sud_lwp *dead_sl = NULL;

	new_sl = kmalloc(sizeof(*new_sl), M_SUD, M_WAITOK | M_ZERO);

	lockmgr(&sud_lock, LK_EXCLUSIVE);
	sp = sud_find_locked(p);
	if (sp == NULL) {
		lockmgr(&sud_lock, LK_RELEASE);
		kfree(new_sl, M_SUD);
		return (ENOENT);
	}
	sl = sud_lwp_find_locked(sp, lp);
	if (stack_top == 0) {
		if (sl != NULL) {
			sl->host_stack = 0;
			if (!sl->has_tcfg) {
				LIST_REMOVE(sl, link);
				sp->nlwps--;
				dead_sl = sl;
				if (!sp->has_proc_cfg && sp->nlwps == 0) {
					if (p->p_sysent == &sud_sysvec)
						__atomic_store_n(&p->p_sysent,
						    sp->orig_sysent,
						    __ATOMIC_RELEASE);
					LIST_REMOVE(sp, link);
					sud_active_procs--;
					dead_sp = sp;
				}
			}
		}
	} else if (sl != NULL) {
		sl->host_stack = stack_top;
	} else {
		new_sl->lwp = lp;
		new_sl->host_stack = stack_top;
		LIST_INSERT_HEAD(&sp->lwps, new_sl, link);
		sp->nlwps++;
		new_sl = NULL;
	}
	lockmgr(&sud_lock, LK_RELEASE);

	if (new_sl != NULL)
		kfree(new_sl, M_SUD);
	if (dead_sl != NULL)
		kfree(dead_sl, M_SUD);
	if (dead_sp != NULL)
		kfree(dead_sp, M_SUD);
	return (0);
}

static void
sud_at_fork(struct proc *parent, struct proc *child, int flags __unused)
{
	struct sud_proc *psp, *csp;

	lockmgr(&sud_lock, LK_EXCLUSIVE);
	psp = sud_find_locked(parent);
	if (psp != NULL) {
		if (psp->has_proc_cfg &&
		    (psp->cfg.flags & SUD_FLAG_INHERIT_FORK)) {
			csp = kmalloc(sizeof(*csp), M_SUD, M_WAITOK | M_ZERO);
			csp->proc = child;
			csp->orig_sysent = psp->orig_sysent;
			csp->has_proc_cfg = 1;
			csp->nlwps = 0;
			LIST_INIT(&csp->lwps);
			csp->cfg = psp->cfg;
			if ((psp->cfg.flags & SUD_FLAG_PER_LWP_STACK) &&
			    psp->nlwps > 0) {
				struct sud_lwp *sl = sud_lwp_find_locked(psp,
				    curthread->td_lwp);
				if (sl != NULL && sl->host_stack != 0)
					csp->cfg.fallback_stack = sl->host_stack;
			}
			LIST_INSERT_HEAD(&sud_proc_list, csp, link);
			sud_active_procs++;
			__atomic_store_n(&child->p_sysent, &sud_sysvec,
			    __ATOMIC_RELEASE);
		} else if (child->p_sysent == &sud_sysvec) {
			__atomic_store_n(&child->p_sysent, psp->orig_sysent,
			    __ATOMIC_RELEASE);
		}
	}
	lockmgr(&sud_lock, LK_RELEASE);
}

static void
sud_at_exit(struct thread *td)
{
	struct proc *p = td->td_proc;
	struct sud_proc *sp;
	struct sud_lwp_head dead_lwps;

	if (p == NULL)
		return;

	LIST_INIT(&dead_lwps);
	lockmgr(&sud_lock, LK_EXCLUSIVE);
	sp = sud_find_locked(p);
	if (sp != NULL) {
		sud_detach_all_lwps_locked(sp, &dead_lwps);
		if (p->p_sysent == &sud_sysvec)
			__atomic_store_n(&p->p_sysent, sp->orig_sysent,
			    __ATOMIC_RELEASE);
		LIST_REMOVE(sp, link);
		sud_active_procs--;
	}
	lockmgr(&sud_lock, LK_RELEASE);

	sud_free_lwps(&dead_lwps);
	if (sp != NULL)
		kfree(sp, M_SUD);
}

static int
sud_open(struct dev_open_args *ap __unused)
{
	return (0);
}

static int
sud_close(struct dev_close_args *ap __unused)
{
	return (0);
}

static int
sud_ioctl(struct dev_ioctl_args *ap)
{
	struct proc *p = curproc;

	switch (ap->a_cmd) {
	case SUD_IOC_GET_VERSION:
		*(uint32_t *)ap->a_data = SUD_VERSION;
		return (0);
	case SUD_IOC_ENABLE:
		return (sud_enable(p, (const struct sud_config *)ap->a_data));
	case SUD_IOC_DISABLE:
		return (sud_disable(p));
	case SUD_IOC_SET_THREAD:
		return (sud_set_thread(p, curthread->td_lwp,
		    (const struct sud_thread_config *)ap->a_data));
	case SUD_IOC_CLEAR_THREAD:
		return (sud_clear_thread(p, curthread->td_lwp));
	case SUD_IOC_SET_STACK:
		return (sud_set_stack(p, curthread->td_lwp,
		    *(const uint64_t *)ap->a_data));
	default:
		return (ENOTTY);
	}
}

static int
sud_modevent(module_t mod __unused, int type, void *data __unused)
{
	int error;

	switch (type) {
	case MOD_LOAD:
		error = at_fork(sud_at_fork);
		if (error != 0)
			return (error);
		error = at_exit(sud_at_exit);
		if (error != 0) {
			rm_at_fork(sud_at_fork);
			return (error);
		}
		sud_dev = make_dev(&sud_cdevsw, 0, UID_ROOT, GID_WHEEL,
		    0660, "sud");
		if (sud_dev == NULL) {
			rm_at_exit(sud_at_exit);
			rm_at_fork(sud_at_fork);
			return (ENXIO);
		}
		kprintf("sud: Userspace Syscall User Dispatch loaded (v%d)\n",
		    SUD_VERSION);
		break;
	case MOD_UNLOAD:
		lockmgr(&sud_lock, LK_EXCLUSIVE);
		if (sud_active_procs > 0) {
			lockmgr(&sud_lock, LK_RELEASE);
			return (EBUSY);
		}
		lockmgr(&sud_lock, LK_RELEASE);
		rm_at_exit(sud_at_exit);
		rm_at_fork(sud_at_fork);
		if (sud_dev != NULL) {
			destroy_dev(sud_dev);
			sud_dev = NULL;
		}
		dev_ops_remove_all(&sud_cdevsw);
		lockuninit(&sud_lock);
		kprintf("sud: unloaded\n");
		break;
	case MOD_SHUTDOWN:
		break;
	default:
		return (EOPNOTSUPP);
	}
	return (0);
}

DEV_MODULE(sud, sud_modevent, NULL);
MODULE_VERSION(sud, SUD_VERSION);
