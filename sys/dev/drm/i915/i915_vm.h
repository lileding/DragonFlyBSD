/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

/* DragonFly page pinning and mappings for i915 GEM objects. */
#ifndef _I915_VM_H_
#define _I915_VM_H_

#include <uvm/uvm_object.h>

struct sg_table;

struct vm_object *i915_vm_reference(struct vm_object *, vm_memattr_t);
struct vm_object *i915_vm_reference_coherent_wc(struct vm_object *);
int i915_vm_pin_pages(struct vm_object *, size_t, struct sg_table *);
void i915_vm_unpin_pages(struct sg_table *, unsigned int, bool, bool);

#endif
