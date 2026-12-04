/*
 * Copyright (c) 2003,2004,2008 The DragonFly Project.  All rights reserved.
 * 
 * This code is derived from software contributed to The DragonFly Project
 * by David Xu <davidxu@t2t2.com> and Matthew Dillon <dillon@backplane.com>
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
 * TLS for arm64 lwps, after pc64's tls.c.  arm64 has one user TLS
 * register, TPIDR_EL0: set_tls_area(2) descriptor 0 sets it.  The pcb's
 * pcb_tpidr_el0 is what the switch code saves and loads; td_tls keeps
 * the base and size as last set.  User code may also write TPIDR_EL0
 * directly, so get_tls_area(2) reports the current register.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sysmsg.h>
#include <sys/kernel.h>
#include <sys/proc.h>
#include <sys/thread.h>
#include <sys/tls.h>

#include <sys/thread2.h>

#include <machine/pcb.h>

/*
 * Set a TLS descriptor.  Only descriptor 0 (TPIDR_EL0) exists.
 */
int
sys_set_tls_area(struct sysmsg *sysmsg, const struct set_tls_area_args *uap)
{
	struct tls_info info;
	int error;

	if (uap->which != 0)
		return (ERANGE);
	if (uap->infosize < 0)
		return (EINVAL);

	/*
	 * Maintain forwards compatibility with future extensions.
	 */
	if (uap->infosize != sizeof(info)) {
		bzero(&info, sizeof(info));
		error = copyin(uap->info, &info,
		    min(sizeof(info), uap->infosize));
	} else {
		error = copyin(uap->info, &info, sizeof(info));
	}
	if (error)
		return (error);
	if (info.size < -1)
		return (EINVAL);

	curthread->td_tls.tls_base = info.base;
	curthread->td_tls.tls_size = info.size;
	set_user_TLS();
	sysmsg->sysmsg_result = 0;
	return (0);
}

/*
 * Return a TLS descriptor.
 */
int
sys_get_tls_area(struct sysmsg *sysmsg __unused,
    const struct get_tls_area_args *uap)
{
	struct tls_info info;
	register_t base;

	if (uap->which != 0)
		return (ERANGE);
	if (uap->infosize < 0)
		return (EINVAL);

	__asm __volatile("mrs %0, tpidr_el0" : "=r" (base));
	info.base = (void *)base;
	info.size = curthread->td_tls.tls_size;
	return (copyout(&info, uap->info, min(sizeof(info), uap->infosize)));
}

/*
 * Load the current thread's TLS register from td_tls.
 */
void
set_user_TLS(void)
{
	thread_t td = curthread;

	crit_enter_quick(td);
	td->td_pcb->pcb_tpidr_el0 = (register_t)td->td_tls.tls_base;
	__asm __volatile("msr tpidr_el0, %0"
	    : : "r" (td->td_pcb->pcb_tpidr_el0));
	crit_exit_quick(td);
}

/*
 * Nothing to check on arm64: any value is a valid TPIDR_EL0.
 */
int
cpu_sanitize_tls(struct savetls *tls __unused)
{
	return (0);
}
