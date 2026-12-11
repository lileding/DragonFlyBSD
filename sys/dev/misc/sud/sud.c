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
#include <vm/vm.h>
#include <machine/pmap.h>
#include <machine/vmparam.h>

#include <machine/frame.h>
#include <machine/pcb.h>
#include <machine/psl.h>
#include <machine/thread.h>

#define SUD_SV_SIZE	560	/* > SYS_MAXSYSCALL (556) and Linux x86_64 nr */

struct sud_proc {
	LIST_ENTRY(sud_proc)	link;
	struct proc		*proc;
	struct sysentvec	*orig_sysent;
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

static __inline uintptr_t
sud_get_gsbase(struct thread *td)
{
	return ((uintptr_t)td->td_tls.info[1].base);
}

static void
sud_cleanup_exec(struct proc *p)
{
	struct sud_proc *sp;

	lockmgr(&sud_lock, LK_EXCLUSIVE);
	sp = sud_find_locked(p);
	if (sp != NULL) {
		if (p->p_sysent == &sud_sysvec)
			__atomic_store_n(&p->p_sysent, sp->orig_sysent,
			    __ATOMIC_RELEASE);
		LIST_REMOVE(sp, link);
		sud_active_procs--;
	}
	lockmgr(&sud_lock, LK_RELEASE);

	if (sp != NULL)
		kfree(sp, M_SUD);
}

static int
sud_dispatch_syscall(struct sysmsg *sysmsg, const void *argp __unused)
{
	struct thread *td = curthread;
	struct proc *p = td->td_proc;
	struct trapframe *frame = sysmsg->sysmsg_frame;
	struct sud_proc *sp;
	struct sud_config cfg;
	int found = 0;
	int dispatch = 0;
	u_int i;

	lockmgr(&sud_lock, LK_SHARED);
	sp = sud_find_locked(p);
	if (sp != NULL) {
		cfg = sp->cfg;
		found = 1;
	}
	lockmgr(&sud_lock, LK_RELEASE);

	if (found) {
		uint64_t rip = (uint64_t)frame->tf_rip;
		int in_range = 0;
		for (i = 0; i < cfg.nranges && i < SUD_MAX_RANGES; i++) {
			if (rip >= cfg.ranges[i].start &&
			    rip < cfg.ranges[i].end) {
				in_range = 1;
				break;
			}
		}
		if (cfg.flags & SUD_FLAG_EXCLUDE_RANGES) {
			uint64_t sigcode_lo = trunc_page64(
			    (uint64_t)PS_STRINGS - 65536ULL);
			if (rip >= sigcode_lo)
				in_range = 1;
			dispatch = !in_range;
		} else {
			dispatch = in_range;
		}
		if (dispatch && (cfg.flags & SUD_FLAG_CHECK_GS_SELECTOR)) {
			uintptr_t gsbase = sud_get_gsbase(td);
			if (gsbase != 0) {
				uint8_t sel = 0;
				if (copyin((const void *)(uintptr_t)(
				    (uint64_t)gsbase + cfg.selector_offset),
				    &sel, sizeof(sel)) == 0 && sel != 0) {
					dispatch = 0;
				}
			}
		}
	}

	if (!dispatch) {
		u_int code = (u_int)frame->tf_rax;
		const struct sysent *real_callp;
		const void *real_argp;

		if (code >= (u_int)SYS_MAXSYSCALL)
			return (ENOSYS);

		real_callp = &sysent[code];
		real_argp = (const void *)&frame->tf_rdi;

		if (__predict_false(real_callp->sy_narg > 6)) {
			register_t *argsdst = (register_t *)&sysmsg->extargs;
			caddr_t params;
			int error;

			const register_t *src = (const register_t *)real_argp;
			for (i = 0; i < 6; i++)
				argsdst[i] = src[i];
			params = (caddr_t)frame->tf_rsp + sizeof(register_t);
			error = copyin(params, &argsdst[6],
			    (real_callp->sy_narg - 6) * sizeof(register_t));
			if (error != 0)
				return (error);
			real_argp = (const void *)argsdst;
		}
		int error = (*real_callp->sy_call)(sysmsg, real_argp);
		if (found && (code == SYS_execve || code == SYS_fexecve) &&
		    (error == 0 || error == EJUSTRETURN)) {
			sud_cleanup_exec(p);
		}
		return (error);
	}

	/*
	 * Dispatch guest syscall back to userspace handler on the host stack.
	 */
	uint64_t host_rsp = 0;
	uintptr_t gsbase = sud_get_gsbase(td);
	if (gsbase != 0) {
		if (copyin((const void *)(uintptr_t)(
		    (uint64_t)gsbase + cfg.stack_offset),
		    &host_rsp, sizeof(host_rsp)) != 0)
			return (EFAULT);
	} else {
		host_rsp = cfg.fallback_stack;
	}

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

	if ((cfg.flags & SUD_FLAG_CHECK_GS_SELECTOR) && gsbase != 0) {
		uint8_t one = 1;
		if (copyout(&one, (void *)(uintptr_t)(
		    (uint64_t)gsbase + cfg.selector_offset),
		    sizeof(one)) != 0)
			return (EFAULT);
	}

	frame->tf_rip = (register_t)cfg.handler_rip;
	frame->tf_rsp = (register_t)dst;
	frame->tf_rdi = (register_t)dst;
	frame->tf_rflags &= ~PSL_D;

	return (EJUSTRETURN);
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
		sp->cfg = *cfg;
		lockmgr(&sud_lock, LK_RELEASE);
		kfree(new_sp, M_SUD);
		return (0);
	}

	new_sp->proc = p;
	new_sp->orig_sysent = p->p_sysent;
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

	lockmgr(&sud_lock, LK_EXCLUSIVE);
	sp = sud_find_locked(p);
	if (sp == NULL) {
		lockmgr(&sud_lock, LK_RELEASE);
		return (ENOENT);
	}
	if (p->p_sysent == &sud_sysvec)
		__atomic_store_n(&p->p_sysent, sp->orig_sysent, __ATOMIC_RELEASE);
	LIST_REMOVE(sp, link);
	sud_active_procs--;
	lockmgr(&sud_lock, LK_RELEASE);

	kfree(sp, M_SUD);
	return (0);
}

static void
sud_at_fork(struct proc *parent, struct proc *child, int flags __unused)
{
	struct sud_proc *psp, *csp;

	lockmgr(&sud_lock, LK_EXCLUSIVE);
	psp = sud_find_locked(parent);
	if (psp != NULL) {
		if (psp->cfg.flags & SUD_FLAG_INHERIT_FORK) {
			csp = kmalloc(sizeof(*csp), M_SUD, M_WAITOK | M_ZERO);
			csp->proc = child;
			csp->orig_sysent = psp->orig_sysent;
			csp->cfg = psp->cfg;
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

	if (p == NULL)
		return;

	lockmgr(&sud_lock, LK_EXCLUSIVE);
	sp = sud_find_locked(p);
	if (sp != NULL) {
		if (p->p_sysent == &sud_sysvec)
			__atomic_store_n(&p->p_sysent, sp->orig_sysent,
			    __ATOMIC_RELEASE);
		LIST_REMOVE(sp, link);
		sud_active_procs--;
	}
	lockmgr(&sud_lock, LK_RELEASE);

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
