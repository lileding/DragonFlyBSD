/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 *
 * DRM PRIME self-sharing boundary for the native NVIDIA driver.
 */

#ifndef _NVDRM_PRIME_H_
#define _NVDRM_PRIME_H_

struct dma_buf;
struct drm_gem_object;

/* Export obj unless its no-share creation flag forbids dma-buf publication. */
struct dma_buf *nvdrm_prime_export(struct drm_gem_object *obj, int flags);

#endif /* _NVDRM_PRIME_H_ */
