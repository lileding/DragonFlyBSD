/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

#ifndef _DFLY_DRM_MM_H_
#define _DFLY_DRM_MM_H_

#include_next <drm/drm_mm.h>

void drm_mm_replace_node(struct drm_mm_node *, struct drm_mm_node *);

#endif
