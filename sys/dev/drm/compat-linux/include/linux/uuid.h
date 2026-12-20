/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

/* OpenBSD and DragonFly use different kernel random-buffer names. */
#ifndef _DFLY_DRM_LINUX_UUID_H_
#define _DFLY_DRM_LINUX_UUID_H_

#include <sys/libkern.h>
#define arc4random_buf karc4random_buf
#include_next <linux/uuid.h>
#undef arc4random_buf

#endif
