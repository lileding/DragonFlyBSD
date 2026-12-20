/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 *
 * TTM device glue for the native NVIDIA GPU driver.
 */

#ifndef _NVGPU_TTM_H_
#define _NVGPU_TTM_H_

#include <sys/types.h>
#include <vm/vm.h>

struct drm_device;
struct cdev_pager_ops;
struct nvgpu_bo;
struct nvgpu_device;
struct ttm_device;
struct ttm_resource;
struct nvgsp_vram_alloc;

/* Initialize the TTM device for the DRM device. */
int nvgpu_ttm_init(struct nvgpu_device *gpu, struct drm_device *ddev);
/* Stop TTM managers after DRM has been unpublished and users are gone. */
void nvgpu_ttm_fini(struct nvgpu_device *gpu);
/* Return the borrowed TTM BO device for BO creation. */
struct ttm_device *nvgpu_ttm_get_bo_device(struct nvgpu_device *gpu);
extern const struct cdev_pager_ops nvgpu_ttm_pager_ops;
struct nvgsp_vram_alloc *nvgpu_ttm_vram_alloc(const struct ttm_resource *res);

#endif /* _NVGPU_TTM_H_ */
