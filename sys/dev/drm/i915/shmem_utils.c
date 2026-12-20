// SPDX-License-Identifier: MIT
/*
 * Copyright © 2020 Intel Corporation
 */

#include <linux/iosys-map.h>
#include <linux/mm.h>
#include <linux/pagemap.h>
#include <linux/shmem_fs.h>
#include <linux/vmalloc.h>

#include "i915_drv.h"
#include "gem/i915_gem_object.h"
#include "gem/i915_gem_lmem.h"
#include "gt/shmem_utils.h"


struct vm_object *
uao_create_from_data(const char *name, void *data, size_t len)
{
	struct vm_object *uao;
	int err;

	uao = uao_create(PAGE_ALIGN(len), 0);
	if (uao == NULL) {
		return ERR_PTR(-ENOMEM);
	}

	err = uao_write(uao, 0, data, len);
	if (err) {
		vm_object_deallocate(uao);
		return ERR_PTR(err);
	}

	return uao;
}

struct vm_object *
uao_create_from_object(struct drm_i915_gem_object *obj)
{
	enum i915_map_type map_type;
	struct vm_object *uao;
	void *ptr;

	if (i915_gem_object_is_shmem(obj)) {
		vm_object_reference_quick(obj->base.uao);
		return obj->base.uao;
	}

	map_type = i915_gem_object_is_lmem(obj) ? I915_MAP_WC : I915_MAP_WB;
	ptr = i915_gem_object_pin_map_unlocked(obj, map_type);
	if (IS_ERR(ptr))
		return ERR_CAST(ptr);

	uao = uao_create_from_data("", ptr, obj->base.size);
	i915_gem_object_unpin_map(obj);

	return uao;
}

#if IS_ENABLED(CONFIG_DRM_I915_SELFTEST)
#include "gt/st_shmem_utils.c"
#endif
