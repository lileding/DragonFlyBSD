/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

/* DragonFly cdev pager ops for radeon GEM/TTM objects. */

#include <vm/vm_pager.h>
#include <drm/drm_drv.h>
#include "radeon.h"
#include "radeon_object.h"

static int
radeon_gem_fault(vm_object_t vm, vm_ooffset_t offset, int prot, vm_page_t *mres)
{
	struct drm_gem_object *gem = vm->handle;
	struct radeon_bo *bo = gem_to_radeon_bo(gem);
	int idx, ret;

	if (!drm_dev_enter(gem->dev, &idx))
		return VM_PAGER_BAD;
	down_read(&bo->rdev->pm.mclk_lock);
	ret = ttm_bo_fault_object_notify(&bo->tbo, vm,
	    offset, prot, mres, radeon_bo_fault_reserve_notify);
	up_read(&bo->rdev->pm.mclk_lock);
	drm_dev_exit(idx);
	return ret;
}

const struct cdev_pager_ops radeon_gem_vm_ops = {
	.cdev_pg_ctor = drm_gem_pager_ctor,
	.cdev_pg_dtor = ttm_bo_vm_dtor,
	.cdev_pg_fault = radeon_gem_fault,
};
