/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 *
 * DRM PRIME self-sharing boundary for the native NVIDIA driver.
 */

#include "nvdrm_prime.h"
#include "nvgpu_bo.h"

#include <drm/drm_prime.h>
#include <linux/err.h>

struct dma_buf *
nvdrm_prime_export(struct drm_gem_object *obj, int flags)
{
	if (!nvgpu_bo_can_share(nvgpu_bo_from_gem(obj)))
		return (ERR_PTR(-EPERM));
	return (drm_gem_prime_export(obj, flags));
}
