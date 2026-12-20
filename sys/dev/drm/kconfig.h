/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

/* DragonFly kernel configuration for the OpenBSD DRM sources. */
#ifndef _DFLY_DRM_KCONFIG_H_
#define _DFLY_DRM_KCONFIG_H_

#include <linux/kconfig.h>
#include <generated/autoconf.h>

/* The Linux API deliberately drops const when returning allocated objects. */
#pragma GCC diagnostic ignored "-Wcast-qual"
#pragma GCC diagnostic ignored "-Wpointer-arith"

#endif
