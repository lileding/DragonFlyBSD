/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

#ifndef _DFLY_DRM_TTM_BO_H_
#define _DFLY_DRM_TTM_BO_H_

#include <linux/cleanup.h>
#include <linux/io.h>
#include <linux/pfn_t.h>
#include <linux/overflow.h>
#include <linux/slab.h>
#include <drm/drm_device.h>
#include <drm/drm_print.h>

/* The TTM cursor uses Linux cleanup classes. Preserve newbus DEFINE_CLASS. */
#pragma push_macro("DEFINE_CLASS")
#undef DEFINE_CLASS
#define DEFINE_CLASS LINUX_DEFINE_CLASS
#include_next <drm/ttm/ttm_bo.h>
#pragma pop_macro("DEFINE_CLASS")

/*
 * pc64 bus_space_map() ignores cache flags. Keep one mapping per caller,
 * so a partial kmap never replaces another caller's unmap handle.
 */
static inline void __iomem *
ttm_resource_ioremap(const struct ttm_resource *mem, unsigned long offset,
    unsigned long size)
{
	phys_addr_t addr;

	if (check_add_overflow(mem->bus.offset, offset, &addr))
		return NULL;
	if (mem->bus.caching == ttm_write_combined)
		return ioremap_wc(addr, size);
	return ioremap(addr, size);
}

extern const struct cdev_pager_ops ttm_bo_vm_ops;
void ttm_bo_vm_dtor(void *);
void ttm_bo_release_mmap(struct ttm_buffer_object *);
int ttm_bo_mmap(struct file *, struct vm_area_struct *, struct ttm_device *);
int ttm_bo_fault_object(struct ttm_buffer_object *, vm_object_t,
    vm_ooffset_t, int, vm_page_t *);
int ttm_bo_fault_object_notify(struct ttm_buffer_object *, vm_object_t,
    vm_ooffset_t, int, vm_page_t *, vm_fault_t (*)(struct ttm_buffer_object *));

#endif
