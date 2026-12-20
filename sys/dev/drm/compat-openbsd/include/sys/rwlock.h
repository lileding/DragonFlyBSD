/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

#ifndef _DRM_OPENBSD_SYS_RWLOCK_H_
#define _DRM_OPENBSD_SYS_RWLOCK_H_

#include <sys/drm_mutex.h>

/* The DRM LinuxKPI already passes these sleeping locks to lockmgr. */
#define rwlock				lock
#define RWLOCK_INITIALIZER(name)	LOCK_INITIALIZER((name), 0, 0)
#define rw_init(rwl, name)		lockinit(drm_lock_ptr(rwl), (name), 0, 0)
/* DragonFly lockmgr has no WITNESS registration to suppress. */
#define RWL_NOWITNESS			0
#define rw_init_flags(rwl, name, flags)	lockinit((rwl), (name), 0, (flags))
#define rw_enter_read(rwl)		((void)lockmgr((rwl), LK_SHARED))
#define rw_exit_read(rwl)		((void)lockmgr((rwl), LK_RELEASE))
#define rw_enter_write(rwl)		((void)lockmgr((rwl), LK_EXCLUSIVE))
#define rw_exit_write(rwl)		((void)lockmgr((rwl), LK_RELEASE))

#endif /* _DRM_OPENBSD_SYS_RWLOCK_H_ */
