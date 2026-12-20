/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

#ifndef _DRM_OBS_CURPROC_H_
#define _DRM_OBS_CURPROC_H_

#include <sys/param.h>
#include <sys/proc.h>
#include <sys/systm.h>

/*
 * Read-only OpenBSD curproc->p_p->ps_{pid,comm} and curproc->p_tid adapter
 * for imported DRM translation units. Kernel threads without a process fall
 * back safely to td_comm / pid 0.
 */
struct drm_obs_process {
	pid_t	ps_pid;
	char	ps_comm[MAXCOMLEN + 1];
};

struct drm_obs_proc {
	lwpid_t			p_tid;
	struct drm_obs_process	*p_p;
	struct drm_obs_process	_ps;
};

static inline struct drm_obs_proc *
drm_obs_curproc_fill(struct drm_obs_proc *op)
{
	struct proc *p = curthread->td_proc;

	op->p_tid = curthread->td_lwp ? curthread->td_lwp->lwp_tid : 0;
	op->_ps.ps_pid = p ? p->p_pid : 0;
	strlcpy(op->_ps.ps_comm, p ? p->p_comm : curthread->td_comm,
	    sizeof(op->_ps.ps_comm));
	op->p_p = &op->_ps;
	return op;
}

#ifndef _DRM_NATIVE_CURPROC_
#undef curproc
#define curproc	drm_obs_curproc_fill(&(struct drm_obs_proc){0})
#endif

#endif
