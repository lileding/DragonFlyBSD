/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

#ifndef _DFLY_DRM_GPU_SCHEDULER_H_
#define _DFLY_DRM_GPU_SCHEDULER_H_

#include_next <drm/gpu_scheduler.h>

void drm_sched_fence_set_parent(struct drm_sched_fence *, struct dma_fence *);

#endif
