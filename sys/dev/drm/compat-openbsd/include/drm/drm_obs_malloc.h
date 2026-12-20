/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

/* OpenBSD typed allocations, forced only for the imported radix tree. */
#ifndef _DRM_OBS_MALLOC_H_
#define _DRM_OBS_MALLOC_H_

#include <linux/slab.h>
#include <linux/kernel.h>
#include <linux/err.h>

#define malloc(size, type, flags)	kmalloc((size), (type), (flags))
#define free(ptr, type, size) do { 				\
	if ((ptr) != NULL) 				\
		_kfree((ptr), (type)); 			\
} while (0)

#endif
