/*-
 * Copyright (c) 2004 Marcel Moolenaar
 * Copyright (c) 2001 Doug Rabson
 * Copyright (c) 2016 The FreeBSD Foundation
 * Copyright (c) 2026 The DragonFly Project.
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include <sys/param.h>
#include <sys/efi.h>
#include <sys/systm.h>
#include <sys/thread2.h>

#include <vm/vm.h>
#include <vm/pmap.h>

#include <machine/cpufunc.h>
#include <machine/efi.h>
#include <machine/metadata.h>
#include <machine/pcb.h>
#include <machine/pte.h>
#include <machine/vmparam.h>

static struct pmap efi_pmap;
static struct pcb_fpu efi_fpu;
static register_t saved_daif, saved_x18;
static vm_paddr_t saved_ttbr0;

void
efi_destroy_1t1_map(void)
{
	pmap_release(&efi_pmap);
	pmap_puninit(&efi_pmap);
}

/* Keep the kernel in TTBR1 and map only runtime descriptors in TTBR0. */
int
efi_create_1t1_map(const struct efi_map_header *map)
{
	const uint8_t *entries;
	const struct efi_md *md;
	vm_paddr_t pa;
	pt_entry_t attrs;
	int have_code = 0;

	pmap_pinit(&efi_pmap);
	entries = (const uint8_t *)map + roundup2(sizeof(*map), 16);
	for (size_t off = 0; off < map->memory_size; off += map->descriptor_size) {
		md = (const void *)(entries + off);
		if ((md->md_attr & EFI_MD_ATTR_RT) == 0 || md->md_pages == 0)
			continue;
		pa = md->md_phys;
		if ((pa & PAGE_MASK) || pa >= VM_MAX_USER_ADDRESS ||
		    md->md_pages > (VM_MAX_USER_ADDRESS - pa) / PAGE_SIZE)
			goto fail;

		/* Runtime code descriptors can also cover writable image data. */
		attrs = ATTR_S1_UXN;
		if (md->md_type == EFI_MD_TYPE_RT_CODE &&
		    (md->md_attr & EFI_MD_ATTR_XP) == 0)
			have_code = 1;
		else
			attrs |= ATTR_S1_PXN;
		if (md->md_attr & EFI_MD_ATTR_RO)
			attrs |= ATTR_S1_AP(ATTR_S1_AP_RO);
		if (md->md_attr & EFI_MD_ATTR_WB)
			attrs |= ATTR_S1_IDX(MAIR_IDX_WRITE_BACK);
		else
			attrs |= ATTR_S1_IDX(MAIR_IDX_DEVICE_nGnRnE);
		for (uint64_t i = 0; i < md->md_pages; i++, pa += PAGE_SIZE)
			pmap_enter_firmware(&efi_pmap, pa, attrs);
	}
	if (have_code) {
		__asm __volatile("dsb ishst" ::: "memory");
		return (0);
	}
fail:
	efi_destroy_1t1_map();
	return (EINVAL);
}

/* The caller serializes firmware calls.  x18 holds DragonFly globaldata. */
void
efi_enter(void)
{
	crit_enter();
	saved_daif = intr_disable();
	__asm __volatile("mov %0, x18" : "=r" (saved_x18));
	__asm __volatile("mrs %0, ttbr0_el1" : "=r" (saved_ttbr0));
	fpu_save(&efi_fpu);
	pmap_load_ttbr0(efi_pmap.pm_l0_paddr);
}

void
efi_leave(void)
{
	__asm __volatile("mov x18, %0" : : "r" (saved_x18) : "memory");
	pmap_load_ttbr0(saved_ttbr0);
	fpu_restore(&efi_fpu);
	intr_restore(saved_daif);
	crit_exit();
}
