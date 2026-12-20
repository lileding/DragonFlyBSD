/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

#ifndef _DRM_DFLY_UVM_OBJECT_H_
#define _DRM_DFLY_UVM_OBJECT_H_

#include <vm/vm_object.h>

typedef vm_ooffset_t voff_t;
typedef vm_size_t vsize_t;
typedef vm_offset_t vaddr_t;

/* Only the imported fault prototype uses the opaque UVM fault context. */
struct uvm_faultinfo;
#define uvm_pagerops	cdev_pager_ops

/* i915 retains native anonymous VM objects for its default contexts. */
#define uvm_object	vm_object
#define uao_detach	vm_object_deallocate

/* DRM uses page-aligned, anonymous backing without UAO flags. */
static inline struct vm_object *
uao_create(vsize_t size, int flags)
{
	if (flags != 0 || (size & PAGE_MASK) != 0)
		return NULL;
	return vm_object_allocate(OBJT_DEFAULT, OFF_TO_IDX(size));
}

/* Discard complete pages, including dirty ones. The caller owns the reference. */
static inline void
uao_purge_pages(struct vm_object *obj, vsize_t size)
{
	vm_pindex_t end = OFF_TO_IDX(size);

	/* An end index of zero means the entire object to DragonFly. */
	if (end != 0)
		vm_object_page_remove(obj, 0, end, FALSE);
}

#endif
