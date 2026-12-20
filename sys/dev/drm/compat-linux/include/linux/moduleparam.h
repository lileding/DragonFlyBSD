/*
 * Copyright (c) 2020 François Tigeot <ftigeot@wolfpond.org>
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice unmodified, this list of conditions, and the following
 *    disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#ifndef _LINUX_MODULEPARAM_H_
#define _LINUX_MODULEPARAM_H_

#include <linux/init.h>
#include <linux/stringify.h>
#include <linux/kernel.h>

#define MODULE_PARM_DESC(name, desc)

#ifdef DRM_TUNABLE_PREFIX
#define _TUNABLE_PREFIX			DRM_TUNABLE_PREFIX
#elif defined(KBUILD_MODNAME)
#define _TUNABLE_PREFIX			KBUILD_MODNAME
#else
#define _TUNABLE_PREFIX			"drm"
#endif
#define _TUNABLE_VAR(name)		_TUNABLE_PREFIX #name

#define TUNABLE_int(name, var)		TUNABLE_INT(_TUNABLE_VAR(.name), &(var))

/* TUNABLE_INT stores an entire int, even when the target is a bool. */
#define TUNABLE_bool(name, var)						\
	static void __tunable_bool_##name(void *arg __unused)		\
	{								\
		int value;						\
		if (TUNABLE_INT_FETCH(_TUNABLE_VAR(.name), &value))	\
			(var) = value != 0;				\
	}								\
	SYSINIT(__tunable_bool_##name, SI_BOOT1_TUNABLES, SI_ORDER_MIDDLE, \
	    __tunable_bool_##name, NULL)

static inline void
drm_tunable_uint_fetch(const char *path, unsigned int *var)
{
	unsigned long val;

	if (kgetenv_ulong(path, &val))
		*var = (unsigned int)val;
}

#define TUNABLE_uint(name, var)						\
	static void __tunable_uint_##name(void *arg __unused)		\
	{								\
		drm_tunable_uint_fetch(_TUNABLE_VAR(.name),		\
		    (unsigned int *)&(var));				\
	}								\
	SYSINIT(__tunable_uint_##name, SI_BOOT1_TUNABLES, SI_ORDER_MIDDLE, \
	    __tunable_uint_##name, NULL)

#define TUNABLE_charp(name, var)	/* kgetenv() could be useful here */

#define module_param(var, type, mode) \
	TUNABLE_##type(var, var)

#define module_param_string(name, var, size, mode) \
	TUNABLE_STR(_TUNABLE_VAR(.name), var, size)

#define module_param_unsafe(var, type, mode)	module_param(var, type, mode)

#define module_param_named(name, var, type, mode) \
	TUNABLE_##type(name, var)

#define module_param_named_unsafe(name, var, type, mode) \
	TUNABLE_##type(name, var)

#endif	/* _LINUX_MODULEPARAM_H_ */
