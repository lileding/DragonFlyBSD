/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

#ifndef _DFLY_DRM_GEM_DMA_HELPER_H_
#define _DFLY_DRM_GEM_DMA_HELPER_H_

#include_next <drm/drm_gem_dma_helper.h>

struct drm_gem_object *drm_gem_dma_prime_import_sg_table(struct drm_device *,
    struct dma_buf_attachment *, struct sg_table *);

/* The GEM pager handles faults. DragonFly has no driver gem_fault hook. */
#undef DRM_GEM_DMA_DRIVER_OPS_WITH_DUMB_CREATE
#define DRM_GEM_DMA_DRIVER_OPS_WITH_DUMB_CREATE(x) .dumb_create = (x)

#endif
