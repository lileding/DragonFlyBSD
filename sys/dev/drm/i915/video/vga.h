/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

#ifndef _DFLY_I915_VIDEO_VGA_H_
#define _DFLY_I915_VIDEO_VGA_H_

#include <asm/io.h>
#include_next <video/vga.h>

/* OpenBSD's VGA code uses the native port-first argument order. */
#define outb(port, value) outbv((port), (value))

#endif
