/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

#ifndef _DRM_PHYS_H_
#define _DRM_PHYS_H_

#include <vm/vm.h>
#include <vm/vm_page.h>

vm_page_t vm_phys_fictitious_to_vm_page(vm_paddr_t, bool);
int vm_phys_fictitious_reg_range(vm_paddr_t, vm_paddr_t, vm_memattr_t);
void vm_phys_fictitious_unreg_range(vm_paddr_t, vm_paddr_t);

#endif
