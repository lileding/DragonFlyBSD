/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

/* DragonFly cdev pager ops for amdgpu GEM/TTM objects. */

#include <vm/vm_pager.h>
#include <drm/drm_drv.h>
#include "amdgpu.h"
#include "amdgpu_object.h"

static int
amdgpu_gem_fault(vm_object_t vm, vm_ooffset_t offset, int prot, vm_page_t *mres)
{
	struct drm_gem_object *gem = vm->handle;
	int idx, ret;

	if (!drm_dev_enter(gem->dev, &idx))
		return VM_PAGER_BAD;
	ret = ttm_bo_fault_object_notify(&gem_to_amdgpu_bo(gem)->tbo, vm,
	    offset, prot, mres, amdgpu_bo_fault_reserve_notify);
	drm_dev_exit(idx);
	return ret;
}

const struct cdev_pager_ops amdgpu_gem_vm_ops = {
	.cdev_pg_ctor = drm_gem_pager_ctor,
	.cdev_pg_dtor = ttm_bo_vm_dtor,
	.cdev_pg_fault = amdgpu_gem_fault,
};
