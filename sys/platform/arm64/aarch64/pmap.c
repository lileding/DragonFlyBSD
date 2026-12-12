/*-
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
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
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE
 * COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT
 * OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*
 * ARM64 pmap - stub implementation for compile-only MVP.
 * Real implementation will follow FreeBSD's arm64 pmap.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/msgbuf.h>
#include <sys/sysctl.h>
#include <sys/vmmeter.h>
#include <sys/spinlock2.h>
#include <sys/thread2.h>
#include <sys/lock.h>
#include <sys/mman.h>

#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/vm_kern.h>
#include <vm/vm_page.h>
#include <vm/vm_map.h>
#include <vm/vm_object.h>
#include <vm/vm_extern.h>
#include <vm/vm_pager.h>
#include <vm/vm_page2.h>
#include <machine/pmap.h>
#include <machine/pte.h>
#include <machine/md_var.h>
#include <machine/pcb.h>

/*
 * Kernel pmap and VM globals
 */
static struct pmap kernel_pmap_store;
struct pmap *kernel_pmap = &kernel_pmap_store;

vm_phystable_t phys_avail[16];
vm_phystable_t dump_avail[16];
long physmem;

/*
 * Direct Map (DMAP) global variables.
 * These track the physical address range mapped into the DMAP region.
 */
vm_paddr_t dmap_phys_base;	/* Lowest physical address in DMAP (2MB aligned) */
vm_paddr_t dmap_phys_max;	/* Highest physical address + 1 */
vm_offset_t dmap_max_addr;	/* Highest virtual address in DMAP */

vm_offset_t virtual_start;
vm_offset_t virtual_end;
vm_offset_t virtual2_start;
vm_offset_t virtual2_end;
vm_offset_t kernel_vm_end;

vm_offset_t KvaStart;
vm_offset_t KvaEnd;
vm_offset_t KvaSize;

/*
 * Page tables from locore.s
 */
extern pd_entry_t ttbr0_l0[];
extern pd_entry_t ttbr0_l1[];
extern pd_entry_t ttbr1_l0[];
extern pd_entry_t ttbr1_l1[];
extern pd_entry_t ttbr1_l2[];

/*
 * Pre-allocated L3 pages for early kernel mappings.
 * 64 pages = 64 * 512 entries = 32768 PTEs = 128MB of mappable KVA.
 * Increased from 16 to handle device driver KVA allocations during boot.
 * This matches FreeBSD's approach for early boot before kmalloc works.
 */
#define NKERN_L3_PAGES	64
static pt_entry_t kern_l3_pages[NKERN_L3_PAGES][Ln_ENTRIES] __aligned(PAGE_SIZE);
static int kern_l3_next = 0;

/*
 * Default PTE bit mappings for ARM64.
 * These map DragonFly's logical bit indices to ARM64 PTE bits.
 */
static uint64_t pmap_bits_default[PG_BITS_SIZE] = {
	[PG_V_IDX]       = ATTR_DESCR_VALID,
	[PG_RW_IDX]      = 0,                    /* 0 = RW on ARM64 */
	[PG_U_IDX]       = ATTR_S1_AP(ATTR_S1_AP_USER),
	[PG_A_IDX]       = ATTR_AF,
	[PG_M_IDX]       = ATTR_DBM,
	[PG_W_IDX]       = (1UL << 55),          /* Software: wired */
	[PG_MANAGED_IDX] = (1UL << 56),          /* Software: managed */
	[PG_NX_IDX]      = ATTR_S1_XN,
};

/*
 * Memory attribute index to PTE bits mapping.
 */
static uint64_t pmap_cache_bits_default[PAT_INDEX_SIZE] = {
	[0] = ATTR_S1_IDX(MAIR_IDX_DEVICE_nGnRnE),
	[1] = ATTR_S1_IDX(MAIR_IDX_UNCACHEABLE),
	[2] = ATTR_S1_IDX(MAIR_IDX_WRITE_BACK),
	[3] = ATTR_S1_IDX(MAIR_IDX_WRITE_THROUGH),
	[4] = ATTR_S1_IDX(MAIR_IDX_DEVICE_nGnRE),
};

/*
 * Protection codes: VM_PROT_* -> PTE bits.
 * Initialized by pmap_init_protection_codes().
 */
static uint64_t protection_codes_default[PROTECTION_CODES_SIZE];

/*
 * Page table walking helper functions.
 * These navigate the ARM64 4-level page table structure.
 */
static __inline pd_entry_t *
pmap_l0(pmap_t pmap, vm_offset_t va)
{
	return (&pmap->pm_l0[pmap_l0_index(va)]);
}

static __inline pd_entry_t *
pmap_l0_to_l1(pd_entry_t *l0, vm_offset_t va)
{
	pd_entry_t l0e = *l0;
	pd_entry_t *l1 = (pd_entry_t *)PHYS_TO_DMAP(l0e & ATTR_ADDR);
	return (&l1[pmap_l1_index(va)]);
}

static __inline pd_entry_t *
pmap_l1_to_l2(pd_entry_t *l1, vm_offset_t va)
{
	pd_entry_t l1e = *l1;
	pd_entry_t *l2 = (pd_entry_t *)PHYS_TO_DMAP(l1e & ATTR_ADDR);
	return (&l2[pmap_l2_index(va)]);
}

static __inline pt_entry_t *
pmap_l2_to_l3(pd_entry_t *l2, vm_offset_t va)
{
	pd_entry_t l2e = *l2;
	pt_entry_t *l3 = (pt_entry_t *)PHYS_TO_DMAP(l2e & ATTR_ADDR);

	return (&l3[pmap_l3_index(va)]);
}

/*
 * Get a pointer to the PTE for a given virtual address.
 * Returns NULL if any level of page table is not present.
 * This is used for operations that need to check if a mapping exists
 * without allocating new page tables.
 */
static pt_entry_t *
pmap_pte(pmap_t pmap, vm_offset_t va)
{
	pd_entry_t *l0, *l1, *l2;

	if (pmap == NULL || pmap->pm_l0 == NULL)
		return (NULL);

	l0 = pmap_l0(pmap, va);
	if ((*l0 & ATTR_DESCR_MASK) != L0_TABLE)
		return (NULL);

	l1 = pmap_l0_to_l1(l0, va);
	if ((*l1 & ATTR_DESCR_MASK) != L1_TABLE)
		return (NULL);

	l2 = pmap_l1_to_l2(l1, va);
	if ((*l2 & ATTR_DESCR_MASK) != L2_TABLE)
		return (NULL);

	return pmap_l2_to_l3(l2, va);
}

/*
 * Allocate a new L3 page table from the pre-allocated pool.
 * This is used during early boot before kmalloc is available.
 *
 * IMPORTANT: Returns a DMAP address for the L3 table to ensure all
 * accesses to the L3 page go through the same virtual alias.
 * This prevents cache coherency issues between BSS and DMAP mappings.
 */
static pt_entry_t *
pmap_alloc_l3(pmap_t pmap __unused, pd_entry_t *l2, vm_offset_t va)
{
	pt_entry_t *l3_bss;
	pt_entry_t *l3_dmap;
	vm_paddr_t l3_pa;

	if (kern_l3_next >= NKERN_L3_PAGES)
		panic("pmap_alloc_l3: no L3 table for va 0x%lx: early pool used "
		    "up, or pmap_growkernel() did not cover it", va);

	/* Get BSS address for zeroing */
	l3_bss = kern_l3_pages[kern_l3_next++];
	bzero(l3_bss, PAGE_SIZE);

	/*
	 * Get physical address of the L3 table. The kern_l3_pages array
	 * is in kernel BSS, so use pmap_kextract() which handles both
	 * DMAP and kernel address translation.
	 */
	l3_pa = pmap_kextract((vm_offset_t)l3_bss);

	/*
	 * Convert to DMAP address for returning. This ensures all subsequent
	 * accesses to this L3 table (via pmap_l2_to_l3) use the same virtual
	 * alias, preventing cache coherency issues.
	 */
	l3_dmap = (pt_entry_t *)PHYS_TO_DMAP(l3_pa);

	/*
	 * Ensure the zero operation is visible through DMAP before we
	 * install the L2 entry and return the DMAP pointer.
	 */
	__asm __volatile("dsb ish" ::: "memory");

	/* Install L2 entry pointing to new L3 table */
	*l2 = l3_pa | L2_TABLE;
	__asm __volatile("dsb ishst" ::: "memory");

	return (&l3_dmap[pmap_l3_index(va)]);
}

/*
 * Get a pointer to the PTE for a given virtual address.
 * Allocates L3 tables as needed from the pre-allocated pool.
 */
static pt_entry_t *
pmap_vtopte(pmap_t pmap, vm_offset_t va)
{
	pd_entry_t *l0, *l1, *l2;

	l0 = pmap_l0(pmap, va);
	if ((*l0 & ATTR_DESCR_MASK) != L0_TABLE)
		panic("pmap_vtopte: no L0 entry for va 0x%lx", va);

	l1 = pmap_l0_to_l1(l0, va);
	if ((*l1 & ATTR_DESCR_MASK) != L1_TABLE)
		panic("pmap_vtopte: no L1 entry for va 0x%lx", va);

	l2 = pmap_l1_to_l2(l1, va);
	if ((*l2 & ATTR_DESCR_MASK) != L2_TABLE) {
		/* Need to allocate L3 table */
		return pmap_alloc_l3(pmap, l2, va);
	}

	return pmap_l2_to_l3(l2, va);
}

/*
 * User address spaces.
 *
 * A user pmap has its own L0 table, loaded in TTBR0, and allocates L1-L3
 * tables on demand from VM pages (vm_page_alloczwq()).  The tables are
 * walked and changed under pm_spin; a missing table is allocated with the
 * spinlock dropped, as the allocation may block.  User mappings are
 * non-global, always PXN, and UXN unless executable.  There are no ASIDs
 * yet: switching TTBR0 invalidates the whole TLB.
 *
 * There are no pv entries: the pmap cannot find the mappings of a page,
 * so pmap_page_protect() and the referenced/modified functions are still
 * stubs.  Pages are wired by the VM system, not by the pmap (only the
 * kernel pmap wires the pages it maps wired).
 */

/*
 * vmspace0's L0 table.  It maps nothing and is what TTBR0 holds while no
 * process address space is loaded (arm64_kernel_ttbr0).
 */
static pd_entry_t pmap0_l0[L0_ENTRIES] __aligned(PAGE_SIZE);
static vm_paddr_t pmap0_l0_paddr;

static vm_page_t
pmap_ptp_alloc(void)
{
	return (vm_page_alloczwq(0, VM_ALLOC_NORMAL | VM_ALLOC_SYSTEM |
	    VM_ALLOC_ZERO | VM_ALLOC_RETRY));
}

static void
pmap_ptp_free(vm_paddr_t pa)
{
	vm_page_freezwq(PHYS_TO_VM_PAGE(pa));
}

static __inline int
pmap_is_table(pd_entry_t e)
{
	return ((e & ATTR_DESCR_MASK) == L0_TABLE);
}

static __inline pd_entry_t *
pmap_table_of(pd_entry_t e)
{
	return ((pd_entry_t *)PHYS_TO_DMAP(e & ATTR_ADDR));
}

/*
 * Return the L3 entry for va in a user pmap, called with pm_spin held.
 * A missing table level is filled with the zeroed page in *ptpp, which
 * the caller allocated; NULL is returned if one is needed and *ptpp is
 * empty.
 */
static pt_entry_t *
pmap_user_l3(pmap_t pmap, vm_offset_t va, vm_page_t *ptpp)
{
	static const int shifts[3] = { L0_SHIFT, L1_SHIFT, L2_SHIFT };
	pd_entry_t *tbl = pmap->pm_l0;
	pd_entry_t *e;
	int i;

	for (i = 0; i < 3; ++i) {
		e = &tbl[(va >> shifts[i]) & Ln_ADDR_MASK];
		if (!pmap_is_table(*e)) {
			if (*ptpp == NULL)
				return (NULL);
			/* the zeroed table must be visible to the walker */
			__asm __volatile("dsb ishst" ::: "memory");
			*e = VM_PAGE_TO_PHYS(*ptpp) | L0_TABLE;
			*ptpp = NULL;
		}
		tbl = pmap_table_of(*e);
	}
	return (&tbl[pmap_l3_index(va)]);
}

/*
 * Build an EL1-only identity mapping in a private, inactive TTBR0.
 * Firmware pages are reserved by EFI and have no managed vm_page.
 */
void
pmap_enter_firmware(pmap_t pmap, vm_paddr_t pa, pt_entry_t attrs)
{
	vm_page_t ptp = NULL;
	pt_entry_t *pte;

	while ((pte = pmap_user_l3(pmap, pa, &ptp)) == NULL)
		ptp = pmap_ptp_alloc();
	*pte = pa | attrs | L3_PAGE | ATTR_AF | ATTR_SH(ATTR_SH_IS);
}

/*
 * Make the instruction cache coherent with data written to [va, va+len)
 * (a DMAP alias): clean the data cache to the point of unification, then
 * invalidate the instruction cache.
 */
static void
pmap_sync_icache(vm_offset_t va, vm_size_t len)
{
	uint64_t ctr;
	vm_offset_t a;
	vm_size_t line;

	__asm __volatile("mrs %0, ctr_el0" : "=r" (ctr));
	line = 4UL << ((ctr >> 16) & 0xf);		/* DminLine */
	for (a = va & ~(line - 1); a < va + len; a += line)
		__asm __volatile("dc cvau, %0" : : "r" (a) : "memory");
	__asm __volatile(
	    "dsb ish\n"
	    "ic ialluis\n"
	    "dsb ish\n"
	    "isb" ::: "memory");
}

/*
 * Load TTBR0.  Without ASIDs the previous address space's TLB entries
 * have to go.  Must match cpu_heavy_restore in swtch.s.
 */
void
pmap_load_ttbr0(vm_paddr_t ttbr0)
{
	uint64_t cur;

	__asm __volatile("mrs %0, ttbr0_el1" : "=r" (cur));
	if (cur == ttbr0)
		return;
	__asm __volatile(
	    "msr ttbr0_el1, %0\n"
	    "isb\n"
	    "dsb ishst\n"
	    "tlbi vmalle1\n"
	    "dsb nsh\n"
	    "isb" : : "r" (ttbr0) : "memory");
}

static void
pmap_init_user_bits(pmap_t pmap)
{
	bcopy(kernel_pmap->pmap_bits, pmap->pmap_bits,
	    sizeof(pmap->pmap_bits));
	bcopy(kernel_pmap->pmap_cache_bits_pte, pmap->pmap_cache_bits_pte,
	    sizeof(pmap->pmap_cache_bits_pte));
	bcopy(kernel_pmap->protection_codes, pmap->protection_codes,
	    sizeof(pmap->protection_codes));
}

/*
 * Invalidate the TLB entries of a few pages, or of everything.
 */
#define	PMAP_INVAL_MAX	16

struct pmap_inval {
	int		count;
	vm_offset_t	va[PMAP_INVAL_MAX];
};

static __inline void
pmap_inval_add(struct pmap_inval *inv, vm_offset_t va)
{
	if (inv->count < PMAP_INVAL_MAX)
		inv->va[inv->count] = va;
	inv->count++;
}

static void
pmap_inval_done(struct pmap_inval *inv)
{
	int i;

	if (inv->count == 0)
		return;
	__asm __volatile("dsb ishst" ::: "memory");
	if (inv->count > PMAP_INVAL_MAX) {
		__asm __volatile("tlbi vmalle1is" ::: "memory");
	} else {
		for (i = 0; i < inv->count; ++i) {
			__asm __volatile("tlbi vaae1is, %0"
			    : : "r" (inv->va[i] >> PAGE_SHIFT) : "memory");
		}
	}
	__asm __volatile("dsb ish\nisb" ::: "memory");
}

/*
 * Walk the L3 entries of [sva, eva), skipping unmapped L0-L2 ranges, and
 * call func on each valid one.  Block mappings (the DMAP) are skipped.
 */
static void
pmap_walk_l3(pmap_t pmap, vm_offset_t sva, vm_offset_t eva,
    void (*func)(pmap_t, vm_offset_t, pt_entry_t *, void *), void *arg)
{
	pd_entry_t *l0, *l1, *l2;
	pt_entry_t *l3;
	vm_offset_t va, next;

	for (va = sva; va < eva; va = next) {
		l0 = &pmap->pm_l0[pmap_l0_index(va)];
		if (!pmap_is_table(*l0)) {
			next = (va + L0_SIZE) & ~L0_OFFSET;
			goto skip;
		}
		l1 = &pmap_table_of(*l0)[pmap_l1_index(va)];
		if (!pmap_is_table(*l1)) {
			next = (va + L1_SIZE) & ~L1_OFFSET;
			goto skip;
		}
		l2 = &pmap_table_of(*l1)[pmap_l2_index(va)];
		if (!pmap_is_table(*l2)) {
			next = (va + L2_SIZE) & ~L2_OFFSET;
			goto skip;
		}
		l3 = &pmap_table_of(*l2)[pmap_l3_index(va)];
		next = va + PAGE_SIZE;
		if (*l3 & ATTR_DESCR_VALID)
			func(pmap, va, l3, arg);
skip:
		if (next <= va)		/* wrapped at the top of the space */
			break;
	}
}

/*
 * Initialize the pmap module.
 */
void
pmap_init(void)
{
}

/*
 * Secondary pmap initialization.
 */
void
pmap_init2(void)
{
}

/*
 * Initialize vmspace0's pmap (proc0).  It maps nothing; its L0 table also
 * becomes the TTBR0 used when no process address space is loaded.
 */
void
pmap_pinit0(struct pmap *pmap)
{
	pmap0_l0_paddr = pmap_kextract((vm_offset_t)pmap0_l0);
	pmap->pm_l0 = (pd_entry_t *)PHYS_TO_DMAP(pmap0_l0_paddr);
	pmap->pm_l0_paddr = pmap0_l0_paddr;
	pmap->pm_stats.resident_count = 0;
	pmap->pm_stats.wired_count = 0;
	spin_init(&pmap->pm_spin, "pmap0");
	pmap_init_user_bits(pmap);
	arm64_kernel_ttbr0 = pmap0_l0_paddr;
}

/*
 * Initialize a user pmap.  vmspaces are cached, so the pmap may still
 * have the (empty) L0 table of a previous use.
 */
void
pmap_pinit(struct pmap *pmap)
{
	vm_page_t m;

	if (pmap->pm_l0 == NULL) {
		m = pmap_ptp_alloc();
		pmap->pm_l0_paddr = VM_PAGE_TO_PHYS(m);
		pmap->pm_l0 = (pd_entry_t *)PHYS_TO_DMAP(pmap->pm_l0_paddr);
	}
	pmap->pm_stats.resident_count = 0;
	pmap->pm_stats.wired_count = 0;
	spin_init(&pmap->pm_spin, "pmap");
	pmap_init_user_bits(pmap);
}

/*
 * Secondary pmap initialization after first process is created.
 */
void
pmap_pinit2(struct pmap *pmap)
{
}

/*
 * Free the L0 table of a user pmap whose vmspace is being destroyed.
 */
void
pmap_puninit(struct pmap *pmap)
{
	if (pmap->pm_l0 == NULL || pmap == kernel_pmap ||
	    pmap->pm_l0_paddr == pmap0_l0_paddr)
		return;
	pmap_ptp_free(pmap->pm_l0_paddr);
	pmap->pm_l0 = NULL;
	pmap->pm_l0_paddr = 0;
}

/*
 * Free the L1-L3 tables of a user pmap that maps nothing any more,
 * leaving an empty L0 table for pmap_pinit() to reuse.
 */
void
pmap_release(struct pmap *pmap)
{
	pd_entry_t *l1, *l2;
	int i, j, k;

	if (pmap->pm_l0 == NULL || pmap == kernel_pmap ||
	    pmap->pm_l0_paddr == pmap0_l0_paddr)
		return;
	if (pmap->pm_stats.resident_count != 0) {
		kprintf("pmap_release: pmap %p still has %ld pages\n",
		    pmap, pmap->pm_stats.resident_count);
	}
	for (i = 0; i < L0_ENTRIES; ++i) {
		if (!pmap_is_table(pmap->pm_l0[i]))
			continue;
		l1 = pmap_table_of(pmap->pm_l0[i]);
		for (j = 0; j < Ln_ENTRIES; ++j) {
			if (!pmap_is_table(l1[j]))
				continue;
			l2 = pmap_table_of(l1[j]);
			for (k = 0; k < Ln_ENTRIES; ++k) {
				if (pmap_is_table(l2[k]))
					pmap_ptp_free(l2[k] & ATTR_ADDR);
			}
			pmap_ptp_free(l1[j] & ATTR_ADDR);
		}
		pmap_ptp_free(pmap->pm_l0[i] & ATTR_ADDR);
		pmap->pm_l0[i] = 0;
	}
	__asm __volatile("dsb ishst; tlbi vmalle1is; dsb ish; isb" ::: "memory");
}

/*
 * Reference the pmap.
 */
void
pmap_reference(struct pmap *pmap __unused)
{
}

/*
 * Create a pv_entry for the mapping.
 */
void
pmap_page_init(struct vm_page *m __unused)
{
}

/*
 * Initialize the thread pmap.
 *
 * Set up td_pcb at the top of the kernel stack, properly aligned.
 * This is called from lwkt_init_thread() after td_kstack is set.
 */
void
pmap_init_thread(struct thread *td)
{
	/* Place PCB at top of kernel stack, 16-byte aligned */
	td->td_pcb = (struct pcb *)(td->td_kstack + td->td_kstack_size) - 1;
	td->td_pcb = (struct pcb *)((intptr_t)td->td_pcb & ~(intptr_t)0xF);
	td->td_sp = (char *)td->td_pcb;
}

/*
 * Initialize the proc pmap.
 */
void
pmap_init_proc(struct proc *p __unused)
{
}

/*
 * Enter a mapping.
 *
 * Maps a physical page into the given pmap's address space with the
 * specified protection. Updates vm_page flags and pmap statistics.
 */
static void pmap_removed_pte(pmap_t pmap, vm_page_t m, pt_entry_t pte);

/*
 * Mark a page mapped (and writeable) in its flags.
 */
static void
pmap_page_mapped(vm_page_t m, vm_prot_t prot)
{
	int flags, nflags;

	flags = m->flags;
	for (;;) {
		nflags = PG_MAPPED;
		if (prot & VM_PROT_WRITE)
			nflags |= PG_WRITEABLE;
		if (flags & PG_MAPPED)
			nflags |= PG_MAPPEDMULTI;
		if (flags == (flags | nflags))
			break;
		if (atomic_fcmpset_int(&m->flags, &flags, flags | nflags))
			break;
	}
}

/*
 * pmap_enter() for a user pmap.
 */
static void
pmap_enter_user(pmap_t pmap, vm_offset_t va, vm_page_t m, vm_prot_t prot,
    boolean_t wired)
{
	pt_entry_t *ptep;
	pt_entry_t newpte, oldpte;
	vm_page_t ptp = NULL;
	vm_page_t om;
	vm_paddr_t pa;

	KASSERT(va < VM_MAX_USER_ADDRESS,
	    ("pmap_enter: kernel address 0x%lx in a user pmap", va));
	pa = VM_PAGE_TO_PHYS(m);

	newpte = pa | L3_PAGE | ATTR_AF | ATTR_SH(ATTR_SH_IS) |
	    ATTR_S1_IDX(MAIR_IDX_WRITE_BACK) | ATTR_S1_nG |
	    ATTR_S1_AP(ATTR_S1_AP_USER) | ATTR_S1_PXN;
	if ((prot & VM_PROT_WRITE) == 0)
		newpte |= ATTR_S1_AP(ATTR_S1_AP_RO);
	if ((prot & VM_PROT_EXECUTE) == 0)
		newpte |= ATTR_S1_UXN;
	if (wired)
		newpte |= pmap->pmap_bits[PG_W_IDX];
	if ((m->flags & PG_FICTITIOUS) == 0)
		newpte |= pmap->pmap_bits[PG_MANAGED_IDX];

	/*
	 * There is no hardware dirty bit (ARMv8.0).  A managed page is only
	 * mapped writable once it is dirty: vm_fault() dirties it before
	 * entering it for a write fault, and a write to a clean page that
	 * was mapped for reading faults and comes back here dirty.  So a
	 * writable mapping always means a modified page, which is what
	 * pmap_is_modified() and pmap_clear_modify() rely on.
	 */
	if ((prot & VM_PROT_WRITE) && (m->flags & PG_FICTITIOUS) == 0 &&
	    m->dirty != VM_PAGE_BITS_ALL) {
		prot &= ~VM_PROT_WRITE;
		newpte |= ATTR_S1_AP(ATTR_S1_AP_RO);
	}

	/* The instruction cache has to see what was written to the page */
	if (prot & VM_PROT_EXECUTE)
		pmap_sync_icache(PHYS_TO_DMAP(pa), PAGE_SIZE);

	pmap_page_mapped(m, prot);

	for (;;) {
		spin_lock(&pmap->pm_spin);
		ptep = pmap_user_l3(pmap, va, &ptp);
		if (ptep != NULL)
			break;
		spin_unlock(&pmap->pm_spin);
		ptp = pmap_ptp_alloc();
	}
	oldpte = *ptep;
	if (oldpte & ATTR_DESCR_VALID) {
		/* break-before-make: invalidate the old entry first */
		*ptep = 0;
		__asm __volatile(
		    "dsb ishst\n"
		    "tlbi vaae1is, %0\n"
		    "dsb ish" : : "r" (va >> PAGE_SHIFT) : "memory");
	} else {
		pmap->pm_stats.resident_count++;
	}
	*ptep = newpte;
	__asm __volatile("dsb ishst\nisb" ::: "memory");
	if ((oldpte & pmap->pmap_bits[PG_W_IDX]) && !wired)
		pmap->pm_stats.wired_count--;
	else if (wired && (oldpte & pmap->pmap_bits[PG_W_IDX]) == 0)
		pmap->pm_stats.wired_count++;
	spin_unlock(&pmap->pm_spin);

	/* A different page was mapped here before */
	if ((oldpte & ATTR_DESCR_VALID) && (oldpte & ATTR_ADDR) != pa &&
	    (oldpte & pmap->pmap_bits[PG_MANAGED_IDX])) {
		om = PHYS_TO_VM_PAGE(oldpte & ATTR_ADDR);
		if (om != NULL)
			pmap_removed_pte(pmap, om, oldpte);
	}
	if (ptp != NULL)
		pmap_ptp_free(VM_PAGE_TO_PHYS(ptp));
}

void
pmap_enter(pmap_t pmap, vm_offset_t va, struct vm_page *m, vm_prot_t prot,
    boolean_t wired, struct vm_map_entry *entry __unused)
{
	pt_entry_t *ptep;
	pt_entry_t newpte, origpte;
	vm_paddr_t pa;
	int flags, nflags;

	if (pmap == NULL)
		return;
	if (pmap != kernel_pmap) {
		pmap_enter_user(pmap, trunc_page(va), m, prot, wired);
		return;
	}

	va = trunc_page(va);
	pa = VM_PAGE_TO_PHYS(m);

	/* Get PTE pointer */
	ptep = pmap_vtopte(pmap, va);
	origpte = *ptep;

	/* Build new PTE */
	newpte = pa | L3_PAGE | ATTR_AF | ATTR_SH(ATTR_SH_IS);
	newpte |= ATTR_S1_IDX(MAIR_IDX_WRITE_BACK);

	/* Protection bits */
	if (!(prot & VM_PROT_WRITE))
		newpte |= ATTR_S1_AP(ATTR_S1_AP_RO);
	if (!(prot & VM_PROT_EXECUTE))
		newpte |= ATTR_S1_XN;
	if (va < VM_MAX_USER_ADDRESS)
		newpte |= ATTR_S1_AP(ATTR_S1_AP_USER) | ATTR_S1_PXN;

	/* Software bits */
	if (wired)
		newpte |= pmap->pmap_bits[PG_W_IDX];
	if ((m->flags & PG_FICTITIOUS) == 0)
		newpte |= pmap->pmap_bits[PG_MANAGED_IDX];

	/* Update vm_page flags */
	flags = m->flags;
	for (;;) {
		nflags = PG_MAPPED;
		if (prot & VM_PROT_WRITE)
			nflags |= PG_WRITEABLE;
		if (flags & PG_MAPPED)
			nflags |= PG_MAPPEDMULTI;
		if (flags == (flags | nflags))
			break;
		if (atomic_fcmpset_int(&m->flags, &flags, flags | nflags))
			break;
	}

	/* Store the PTE */
	*ptep = newpte;

	/* TLB invalidate */
	__asm __volatile(
		"dsb ishst\n"
		"tlbi vaae1is, %0\n"
		"dsb ish\n"
		"isb"
		: : "r"(va >> 12)
	);

	/* Update statistics */
	if ((origpte & ATTR_DESCR_VALID) == 0) {
		pmap->pm_stats.resident_count++;
	}
	if (wired && (origpte == 0 || !(origpte & pmap->pmap_bits[PG_W_IDX]))) {
		pmap->pm_stats.wired_count++;
		/*
		 * Wire the page in the VM system.  This increments m->wire_count
		 * which will be decremented by vm_page_unwire() when pmap_unwire()
		 * returns this page during unwiring.
		 */
		if ((m->flags & PG_FICTITIOUS) == 0)
			vm_page_wire(m);
	}
}

/*
 * Handle a removed PTE for a managed page.
 * Clear PG_MAPPED/PG_WRITEABLE flags and unwire if necessary.
 */
static void
pmap_removed_pte(pmap_t pmap, vm_page_t m, pt_entry_t pte)
{
	int flags;
	int nflags;

	/*
	 * Clear PG_MAPPED and PG_WRITEABLE unless the page is mapped
	 * in multiple locations (PG_MAPPEDMULTI).
	 */
	flags = m->flags;
	cpu_ccfence();
	while ((flags & PG_MAPPEDMULTI) == 0) {
		nflags = flags & ~(PG_MAPPED | PG_WRITEABLE);
		if (atomic_fcmpset_int(&m->flags, &flags, nflags))
			break;
	}

	/*
	 * If the kernel pmap wired the page (pmap_enter()), unwire it now.
	 * User pages are wired by the VM system.
	 */
	if (pmap == kernel_pmap && (pte & pmap->pmap_bits[PG_W_IDX]))
		vm_page_unwire(m, -1);
}

static void
pmap_remove_l3(pmap_t pmap, vm_offset_t va, pt_entry_t *l3, void *arg)
{
	struct pmap_inval *inv = arg;
	pt_entry_t oldpte;
	vm_page_t m;

	oldpte = *l3;
	*l3 = 0;
	pmap->pm_stats.resident_count--;
	if (oldpte & pmap->pmap_bits[PG_W_IDX])
		pmap->pm_stats.wired_count--;
	if (oldpte & pmap->pmap_bits[PG_MANAGED_IDX]) {
		m = PHYS_TO_VM_PAGE(oldpte & ATTR_ADDR);
		if (m != NULL)
			pmap_removed_pte(pmap, m, oldpte);
	}
	pmap_inval_add(inv, va);
}

/*
 * Remove the mappings of [sva, eva).
 */
void
pmap_remove(pmap_t pmap, vm_offset_t sva, vm_offset_t eva)
{
	struct pmap_inval inv;

	if (pmap == NULL || pmap->pm_l0 == NULL)
		return;
	inv.count = 0;
	if (pmap != kernel_pmap)
		spin_lock(&pmap->pm_spin);
	pmap_walk_l3(pmap, trunc_page(sva), eva, pmap_remove_l3, &inv);
	pmap_inval_done(&inv);
	if (pmap != kernel_pmap)
		spin_unlock(&pmap->pm_spin);
}

struct pmap_protect_arg {
	struct pmap_inval inv;
	vm_prot_t	prot;
};

static void
pmap_protect_l3(pmap_t pmap, vm_offset_t va, pt_entry_t *l3, void *arg)
{
	struct pmap_protect_arg *pa = arg;
	pt_entry_t oldpte, newpte;

	oldpte = *l3;
	newpte = oldpte | ATTR_S1_AP(ATTR_S1_AP_RO);
	if ((pa->prot & VM_PROT_EXECUTE) == 0) {
		newpte |= (pmap == kernel_pmap) ? ATTR_S1_XN : ATTR_S1_UXN;
	}
	if (newpte != oldpte) {
		*l3 = newpte;
		pmap_inval_add(&pa->inv, va);
	}
}

/*
 * Lower the protection of the mappings in [sva, eva).  Write access is
 * only ever removed here, it comes back through faults.
 */
void
pmap_protect(pmap_t pmap, vm_offset_t sva, vm_offset_t eva, vm_prot_t prot)
{
	struct pmap_protect_arg arg;

	if (pmap == NULL || pmap->pm_l0 == NULL)
		return;
	if ((prot & (VM_PROT_READ | VM_PROT_EXECUTE)) == VM_PROT_NONE) {
		pmap_remove(pmap, sva, eva);
		return;
	}
	if (prot & VM_PROT_WRITE)
		return;

	arg.inv.count = 0;
	arg.prot = prot;
	if (pmap != kernel_pmap)
		spin_lock(&pmap->pm_spin);
	pmap_walk_l3(pmap, trunc_page(sva), eva, pmap_protect_l3, &arg);
	pmap_inval_done(&arg.inv);
	if (pmap != kernel_pmap)
		spin_unlock(&pmap->pm_spin);
}

/*
 * Unwire a page.
 *
 * Called in a loop by vm_fault_unwire() with va < end condition.
 * MUST advance *vap to prevent infinite loops.
 *
 * For a full implementation, this would:
 * - Look up the PTE for *vap
 * - Clear the wired bit if present
 * - Return the vm_page if found
 * - Decrement pmap wired_count stats
 *
 * For now, we implement a minimal version that just advances
 * the address and optionally clears wired bits if found.
 */
vm_page_t
pmap_unwire(pmap_t pmap, vm_offset_t *vap)
{
	pt_entry_t *ptep;
	pt_entry_t pte;
	vm_page_t m = NULL;
	vm_offset_t va = *vap;

	/* Always advance the address to prevent infinite loops */
	*vap = va + PAGE_SIZE;

	if (pmap == NULL)
		return (NULL);
	if (pmap != kernel_pmap)
		spin_lock(&pmap->pm_spin);

	/* Try to find the PTE */
	ptep = pmap_pte(pmap, va);
	pte = (ptep != NULL) ? *ptep : 0;
	if ((pte & ATTR_DESCR_VALID) == 0) {
		if (pmap != kernel_pmap)
			spin_unlock(&pmap->pm_spin);
		return (NULL);
	}

	/* Check if page is wired */
	if (pte & pmap->pmap_bits[PG_W_IDX]) {
		/* Clear wired bit */
		*ptep = pte & ~pmap->pmap_bits[PG_W_IDX];
		pmap->pm_stats.wired_count--;

		/* TLB invalidate this page */
		__asm __volatile(
			"dsb ishst\n"
			"tlbi vaae1is, %0\n"
			"dsb ish\n"
			"isb"
			: : "r"(va >> 12)
		);

		/* Return the vm_page if managed */
		if (pte & pmap->pmap_bits[PG_MANAGED_IDX]) {
			vm_paddr_t pa = pte & ATTR_ADDR;
			m = PHYS_TO_VM_PAGE(pa);
		}
	}
	if (pmap != kernel_pmap)
		spin_unlock(&pmap->pm_spin);

	return (m);
}

/*
 * Copy mappings from one pmap to another.
 */
void
pmap_copy(pmap_t dst_pmap __unused, pmap_t src_pmap __unused,
    vm_offset_t dst_addr __unused, vm_size_t len __unused,
    vm_offset_t src_addr __unused)
{
}

/*
 * Extract the physical address for a virtual address.
 */
vm_paddr_t
pmap_extract(pmap_t pmap, vm_offset_t va, void **handlep)
{
	pt_entry_t *ptep;
	vm_paddr_t pa = 0;

	if (handlep)
		*handlep = NULL;
	if (pmap == NULL || pmap->pm_l0 == NULL)
		return (0);
	if (pmap == kernel_pmap)
		return (pmap_kextract(va));

	spin_lock(&pmap->pm_spin);
	ptep = pmap_pte(pmap, va);
	if (ptep != NULL && (*ptep & ATTR_DESCR_VALID))
		pa = (*ptep & ATTR_ADDR) | (va & PAGE_MASK);
	spin_unlock(&pmap->pm_spin);
	return (pa);
}

/*
 * Complete extraction.
 */
void
pmap_extract_done(void *handle __unused)
{
}

/*
 * Physical address of the kernel load address.
 * Set by initarm() based on where UEFI loaded us.
 */
vm_paddr_t kern_phys_base = 0x40000000UL;	/* Default QEMU load address */

/*
 * Extract kernel virtual address to physical.
 *
 * For DMAP addresses, use the DMAP_TO_PHYS macro.
 * For kernel text/data/bss addresses (KERNBASE region), use the
 * AT S1E1R instruction to query the MMU for the translation.
 */
vm_paddr_t
pmap_kextract(vm_offset_t va)
{
	uint64_t par;

	/* Check if this is a DMAP address */
	if (va >= DMAP_MIN_ADDRESS && va < DMAP_MAX_ADDRESS)
		return (DMAP_TO_PHYS(va));

	/*
	 * For kernel addresses, use address translation instruction.
	 * AT S1E1R performs a stage 1 EL1 read translation and stores
	 * the result in PAR_EL1.
	 */
	__asm __volatile(
		"at s1e1r, %1\n"
		"isb\n"
		"mrs %0, par_el1"
		: "=r"(par) : "r"(va)
	);

	/* Check for translation failure (bit 0 set) */
	if (par & 1) {
		/*
		 * Translation failed. For kernel BSS during early boot,
		 * fall back to simple KERNBASE-relative calculation.
		 */
		if (va >= KERNBASE)
			return (kern_phys_base + (va - KERNBASE));
		return (0);
	}

	/* Extract physical address from PAR_EL1 */
	return ((par & 0x0000fffffffff000UL) | (va & PAGE_MASK));
}

/*
 * Enter a kernel mapping.
 *
 * Maps a physical address into the kernel address space with
 * read/write/execute permissions and write-back caching.
 */
void
pmap_kenter(vm_offset_t va, vm_paddr_t pa)
{
	pt_entry_t *ptep;
	pt_entry_t npte;

	npte = pa | L3_PAGE | ATTR_AF | ATTR_SH(ATTR_SH_IS) |
	       ATTR_S1_IDX(MAIR_IDX_WRITE_BACK);

	ptep = pmap_vtopte(kernel_pmap, va);
	*ptep = npte;

	/* TLB invalidate */
	__asm __volatile(
		"dsb ishst\n"
		"tlbi vaae1is, %0\n"
		"dsb ish\n"
		"isb"
		: : "r"(va >> 12)
	);
}

/*
 * Enter a kernel mapping without invalidation.
 */
int
pmap_kenter_noinval(vm_offset_t va, vm_paddr_t pa)
{
	pt_entry_t *ptep;
	pt_entry_t npte;

	npte = pa | L3_PAGE | ATTR_AF | ATTR_SH(ATTR_SH_IS) |
	       ATTR_S1_IDX(MAIR_IDX_WRITE_BACK);

	ptep = pmap_vtopte(kernel_pmap, va);
	*ptep = npte;

	/* No TLB invalidate - caller will handle batched invalidation */
	__asm __volatile("dsb ishst" ::: "memory");

	return (0);
}

/*
 * Enter a kernel mapping quickly.
 *
 * Same as pmap_kenter() for now. In the future this could skip
 * locking for single-CPU early boot.
 */
int
pmap_kenter_quick(vm_offset_t va, vm_paddr_t pa)
{
	pmap_kenter(va, pa);
	return (0);
}

/*
 * Remove a kernel mapping.
 *
 * Clear the PTE and invalidate the TLB for this kernel VA.
 */
void
pmap_kremove(vm_offset_t va)
{
	pt_entry_t *ptep;

	ptep = pmap_pte(kernel_pmap, va);
	if (ptep != NULL && (*ptep & ATTR_DESCR_VALID)) {
		*ptep = 0;

		/* TLB invalidate */
		__asm __volatile(
			"dsb ishst\n"
			"tlbi vaae1is, %0\n"
			"dsb ish\n"
			"isb"
			: : "r"(va >> 12)
		);
	}
}

/*
 * Remove a kernel mapping quickly.
 *
 * Same as pmap_kremove() - for ARM64 we always do full TLB invalidation.
 */
void
pmap_kremove_quick(vm_offset_t va)
{
	pmap_kremove(va);
}

/*
 * Enter multiple pages at once.
 *
 * Map an array of vm_pages into consecutive kernel virtual addresses.
 */
void
pmap_qenter(vm_offset_t va, struct vm_page **m, int count)
{
	int i;

	for (i = 0; i < count; i++) {
		pmap_kenter(va, VM_PAGE_TO_PHYS(m[i]));
		va += PAGE_SIZE;
	}
}

/*
 * Enter multiple pages without invalidation.
 *
 * For ARM64 we still do TLB invalidation for safety.
 */
void
pmap_qenter_noinval(vm_offset_t va, struct vm_page **m, int count)
{
	pmap_qenter(va, m, count);
}

/*
 * Remove multiple pages.
 *
 * Unmap consecutive kernel virtual addresses.
 */
void
pmap_qremove(vm_offset_t va, int count)
{
	int i;

	for (i = 0; i < count; i++) {
		pmap_kremove(va);
		va += PAGE_SIZE;
	}
}

/*
 * Remove multiple pages without invalidation.
 *
 * For ARM64 we still do TLB invalidation for safety.
 */
void
pmap_qremove_noinval(vm_offset_t va, int count)
{
	pmap_qremove(va, count);
}

/*
 * Zero a page.
 *
 * With identity DMAP, we can directly access the physical address.
 */
void
pmap_zero_page(vm_paddr_t pa)
{
	bzero((void *)PHYS_TO_DMAP(pa), PAGE_SIZE);
}

/*
 * Zero a page area.
 */
void
pmap_zero_page_area(vm_paddr_t pa, int off, int size)
{
	bzero((char *)PHYS_TO_DMAP(pa) + off, size);
}

/*
 * Copy a page.
 */
void
pmap_copy_page(vm_paddr_t src, vm_paddr_t dst)
{
	bcopy((void *)PHYS_TO_DMAP(src), (void *)PHYS_TO_DMAP(dst), PAGE_SIZE);
}

/*
 * Reverse lookups.  As on pc64 there are no per-page pv lists: the
 * mappings of a page are found through the vm_map_backing entries of
 * its object (object->backing_list), each of which gives a pmap and the
 * address range the object is mapped at, so the page can only be
 * mapped at one address in each.  The L3 entry is looked at and changed
 * with the pmap's spinlock held, which orders it against pmap_enter()
 * and pmap_remove(); the callbacks must not block.
 *
 * Software dirty and referenced bits (no hardware management on
 * ARMv8.0): a writable mapping means a modified page (see
 * pmap_enter_user()), and the access flag is cleared to see whether a
 * page is used again; the access flag fault goes through vm_fault(),
 * which enters the page again.
 */
typedef void (*pmap_backing_fn)(pmap_t, vm_offset_t, pt_entry_t *,
    vm_page_t, void *);

static void
pmap_page_backing_scan(vm_page_t m, pmap_t match, pmap_backing_fn func,
    void *arg)
{
	vm_object_t obj = m->object;
	vm_map_backing_t ba;
	vm_pindex_t start, end;
	vm_paddr_t pa = VM_PAGE_TO_PHYS(m);
	pt_entry_t *ptep;
	vm_offset_t va;
	pmap_t pmap;

	if (obj == NULL)
		return;
	lockmgr(&obj->backing_lk, LK_SHARED);
	TAILQ_FOREACH(ba, &obj->backing_list, entry) {
		if (ba->flags & VM_MAP_BACK_VPAGETABLE)
			continue;
		pmap = ba->pmap;
		if (pmap == NULL || (match != NULL && pmap != match))
			continue;
		start = ba->offset >> PAGE_SHIFT;
		end = start + ((ba->end - ba->start) >> PAGE_SHIFT);
		if (m->pindex < start || m->pindex >= end)
			continue;
		va = ba->start + ((m->pindex - start) << PAGE_SHIFT);
		if (pmap != kernel_pmap)
			spin_lock(&pmap->pm_spin);
		ptep = pmap_pte(pmap, va);
		if (ptep != NULL && (*ptep & ATTR_DESCR_VALID) &&
		    (*ptep & ATTR_ADDR) == pa)
			func(pmap, va, ptep, m, arg);
		if (pmap != kernel_pmap)
			spin_unlock(&pmap->pm_spin);
	}
	lockmgr(&obj->backing_lk, LK_RELEASE);
}

static __inline void
pmap_inval_page(vm_offset_t va)
{
	__asm __volatile(
	    "dsb ishst\n"
	    "tlbi vaae1is, %0\n"
	    "dsb ish\n"
	    "isb" : : "r" (va >> PAGE_SHIFT) : "memory");
}

static __inline int
pmap_pte_writable(pt_entry_t pte)
{
	return ((pte & ATTR_S1_AP(ATTR_S1_AP_RO)) == 0);
}

/* Remove the mapping */
static void
pmap_backing_remove(pmap_t pmap, vm_offset_t va, pt_entry_t *ptep,
    vm_page_t m, void *arg __unused)
{
	pt_entry_t pte = *ptep;

	*ptep = 0;
	pmap_inval_page(va);
	pmap->pm_stats.resident_count--;
	if (pte & pmap->pmap_bits[PG_W_IDX])
		pmap->pm_stats.wired_count--;
	if (pte & pmap->pmap_bits[PG_MANAGED_IDX]) {
		if (pmap_pte_writable(pte))
			vm_page_dirty(m);
		if (pte & ATTR_AF)
			vm_page_flag_set(m, PG_REFERENCED);
		pmap_removed_pte(pmap, m, pte);
	}
}

/* Make the mapping read only; *arg != 0: the page was written to */
static void
pmap_backing_write_protect(pmap_t pmap __unused, vm_offset_t va,
    pt_entry_t *ptep, vm_page_t m, void *arg)
{
	pt_entry_t pte = *ptep;

	if (!pmap_pte_writable(pte))
		return;
	if (*(int *)arg)
		vm_page_dirty(m);
	*ptep = pte | ATTR_S1_AP(ATTR_S1_AP_RO);
	pmap_inval_page(va);
}

/* Is the mapping writable (the page modified)? */
static void
pmap_backing_test_writable(pmap_t pmap __unused, vm_offset_t va __unused,
    pt_entry_t *ptep, vm_page_t m __unused, void *arg)
{
	if (pmap_pte_writable(*ptep))
		*(int *)arg = 1;
}

/* Clear the access flag, counting the mappings that had it */
static void
pmap_backing_clear_af(pmap_t pmap, vm_offset_t va, pt_entry_t *ptep,
    vm_page_t m __unused, void *arg)
{
	pt_entry_t pte = *ptep;

	/* kernel mappings are left alone, kernel accesses must not fault */
	if ((pte & ATTR_AF) == 0 || pmap == kernel_pmap)
		return;
	*ptep = pte & ~ATTR_AF;
	pmap_inval_page(va);
	++*(int *)arg;
}

/*
 * Has the page been modified through a mapping?
 */
boolean_t
pmap_is_modified(struct vm_page *m)
{
	int found = 0;

	if ((m->flags & (PG_FICTITIOUS | PG_WRITEABLE)) != PG_WRITEABLE)
		return (FALSE);
	pmap_page_backing_scan(m, NULL, pmap_backing_test_writable, &found);
	return (found ? TRUE : FALSE);
}

/*
 * Clear the modified state: make the mappings read only, so that the
 * next write faults and dirties the page again.
 */
void
pmap_clear_modify(struct vm_page *m)
{
	int dirty = 0;

	if ((m->flags & (PG_FICTITIOUS | PG_WRITEABLE)) != PG_WRITEABLE)
		return;
	pmap_page_backing_scan(m, NULL, pmap_backing_write_protect, &dirty);
	vm_page_flag_clear(m, PG_WRITEABLE);
}

/*
 * Clear the referenced state of the mappings.
 */
void
pmap_clear_reference(struct vm_page *m)
{
	int count = 0;

	if ((m->flags & (PG_FICTITIOUS | PG_MAPPED)) != PG_MAPPED)
		return;
	pmap_page_backing_scan(m, NULL, pmap_backing_clear_af, &count);
}

/*
 * Return how many mappings referenced the page since the last call
 * (up to a few) and clear their referenced state.
 */
int
pmap_ts_referenced(struct vm_page *m)
{
	int count = 0;

	if ((m->flags & (PG_FICTITIOUS | PG_MAPPED)) != PG_MAPPED)
		return (0);
	pmap_page_backing_scan(m, NULL, pmap_backing_clear_af, &count);
	return (count > 4 ? 4 : count);
}

/*
 * Lower the protection of all mappings of a page: read only (keeping
 * the modification in the page's dirty bits) or no access at all.
 */
void
pmap_page_protect(struct vm_page *m, vm_prot_t prot)
{
	int dirty = 1;

	if (prot & VM_PROT_WRITE)
		return;
	if (prot & (VM_PROT_READ | VM_PROT_EXECUTE)) {
		if ((m->flags & PG_WRITEABLE) == 0)
			return;
		pmap_page_backing_scan(m, NULL, pmap_backing_write_protect,
		    &dirty);
		vm_page_flag_clear(m, PG_WRITEABLE);
	} else {
		if ((m->flags & PG_MAPPED) == 0)
			return;
		pmap_page_backing_scan(m, NULL, pmap_backing_remove, NULL);
		vm_page_flag_clear(m, PG_MAPPED | PG_MAPPEDMULTI |
		    PG_WRITEABLE);
	}
}

/*
 * Synchronize mapped state.
 */
int
pmap_mapped_sync(struct vm_page *m)
{
	return (m->flags);
}

/*
 * Collect garbage.
 */
void
pmap_collect(void)
{
}

/*
 * Remove all pages from a pmap.
 */
void
pmap_remove_pages(pmap_t pmap, vm_offset_t sva, vm_offset_t eva)
{
	pmap_remove(pmap, sva, eva);
}

/*
 * Remove the mapping of a page in one pmap.
 */
void
pmap_remove_specific(pmap_t pmap, struct vm_page *m)
{
	if ((m->flags & PG_MAPPED) == 0)
		return;
	pmap_page_backing_scan(m, pmap, pmap_backing_remove, NULL);
}

/*
 * Give a kernel L0-L2 entry a new, zeroed table from a VM page.
 */
static void
pmap_kernel_ptp_alloc(pd_entry_t *e)
{
	vm_page_t m;

	m = vm_page_alloczwq(0, VM_ALLOC_NORMAL | VM_ALLOC_SYSTEM |
	    VM_ALLOC_INTERRUPT | VM_ALLOC_ZERO);
	if (m == NULL)
		panic("pmap_growkernel: no memory to grow kernel");
	__asm __volatile("dsb ishst" ::: "memory");
	*e = VM_PAGE_TO_PHYS(m) | L0_TABLE;
	__asm __volatile("dsb ishst" ::: "memory");
}

/*
 * Make sure [kstart, kend) has kernel page tables down to L3, so that
 * pmap_kenter() and friends never have to allocate one.  Called by
 * vm_map_findspace() with the kernel_map locked whenever the kernel_map
 * grows past kernel_vm_end.  As on pc64, a gap above kernel_vm_end is
 * filled too.  Tables come from VM pages; existing tables and block
 * mappings (the kernel image) are left alone.
 */
void
pmap_growkernel(vm_offset_t kstart, vm_offset_t kend)
{
	pd_entry_t *l0, *l1, *l2;
	vm_offset_t va;

	if (kstart > kernel_vm_end)
		kstart = kernel_vm_end;
	kstart = rounddown2(kstart, L2_SIZE);
	if (kend > rounddown2(VM_MAX_KERNEL_ADDRESS, L2_SIZE))
		kend = rounddown2(VM_MAX_KERNEL_ADDRESS, L2_SIZE);
	else
		kend = roundup2(kend, L2_SIZE);

	for (va = kstart; va < kend; va += L2_SIZE) {
		l0 = &kernel_pmap->pm_l0[pmap_l0_index(va)];
		if (!pmap_is_table(*l0))
			pmap_kernel_ptp_alloc(l0);
		l1 = &pmap_table_of(*l0)[pmap_l1_index(va)];
		if ((*l1 & ATTR_DESCR_VALID) == 0)
			pmap_kernel_ptp_alloc(l1);
		else if (!pmap_is_table(*l1))
			continue;		/* 1GB block */
		l2 = &pmap_table_of(*l1)[pmap_l2_index(va)];
		if ((*l2 & ATTR_DESCR_VALID) == 0)
			pmap_kernel_ptp_alloc(l2);
	}
	if (kend > kernel_vm_end)
		kernel_vm_end = kend;
}

/*
 * Map physical memory.
 *
 * For arm64, we use the direct map (DMAP) approach like FreeBSD.
 * Physical addresses are directly accessible via PHYS_TO_DMAP().
 * This works because we maintain identity mapping in TTBR0 during
 * early boot, and later will set up a proper DMAP region.
 *
 * The virt pointer is advanced by the mapped size for compatibility
 * with callers that expect sequential virtual allocations.
 */
vm_offset_t
pmap_map(vm_offset_t *virt, vm_paddr_t start, vm_paddr_t end, int prot __unused)
{
	vm_size_t size = end - start;

	/* Advance the virtual address pointer (for caller tracking) */
	if (virt != NULL)
		*virt += size;

	/* Return direct-mapped address */
	return (PHYS_TO_DMAP(start));
}

/*
 * Object initialization.
 */
void
pmap_object_init(struct vm_object *object __unused)
{
}

/*
 * Object free.
 */
void
pmap_object_free(struct vm_object *object __unused)
{
}

/*
 * Initialize page table for object.
 */
void
pmap_object_init_pt(pmap_t pmap __unused, struct vm_map_entry *entry __unused,
    vm_offset_t addr __unused, vm_offset_t size __unused,
    int pagelimit __unused)
{
}

/*
 * Prefault check.
 */
int
pmap_prefault_ok(pmap_t pmap __unused, vm_offset_t addr __unused)
{
	return (0);
}

/*
 * mincore(2) state of a user address, as pc64 reports it.
 */
int
pmap_mincore(pmap_t pmap, vm_offset_t addr)
{
	pt_entry_t *ptep, pte;
	vm_page_t m;
	int val;

	if (pmap == NULL || pmap == kernel_pmap)
		return (0);
	spin_lock(&pmap->pm_spin);
	ptep = pmap_pte(pmap, addr);
	pte = (ptep != NULL) ? *ptep : 0;
	spin_unlock(&pmap->pm_spin);
	if ((pte & ATTR_DESCR_VALID) == 0)
		return (0);

	val = MINCORE_INCORE;
	if (pte & pmap->pmap_bits[PG_MANAGED_IDX])
		m = PHYS_TO_VM_PAGE(pte & ATTR_ADDR);
	else
		m = NULL;

	/* Modified by us, or someone */
	if (pmap_pte_writable(pte))
		val |= MINCORE_MODIFIED | MINCORE_MODIFIED_OTHER;
	else if (m && (m->dirty || pmap_is_modified(m)))
		val |= MINCORE_MODIFIED_OTHER;

	/* Referenced by us, or someone */
	if (pte & ATTR_AF) {
		val |= MINCORE_REFERENCED | MINCORE_REFERENCED_OTHER;
	} else if (m && ((m->flags & PG_REFERENCED) ||
	    pmap_ts_referenced(m))) {
		val |= MINCORE_REFERENCED_OTHER;
		vm_page_flag_set(m, PG_REFERENCED);
	}
	return (val);
}

/*
 * Maybe threaded check.
 */
void
pmap_maybethreaded(pmap_t pmap __unused)
{
}

/*
 * Invalidate range.
 */
void
pmap_invalidate_range(pmap_t pmap __unused, vm_offset_t sva __unused,
    vm_offset_t eva __unused)
{
}

/*
 * Get physical address.
 */
vm_offset_t
pmap_phys_address(vm_pindex_t ppn __unused)
{
	return (0);
}

/*
 * Provide address hint.
 */
vm_offset_t
pmap_addr_hint(struct vm_object *obj __unused, vm_offset_t addr,
    vm_size_t size __unused)
{
	return (addr);
}

/*
 * Replace VM in LWP.
 */
void
pmap_replacevm(struct proc *p, struct vmspace *newvm, int adjrefs)
{
	struct vmspace *oldvm;
	struct lwp *lp;

	oldvm = p->p_vmspace;
	if (oldvm != newvm) {
		if (adjrefs)
			vmspace_ref(newvm);
		p->p_vmspace = newvm;
		KKASSERT(p->p_nthreads == 1);
		lp = RB_ROOT(&p->p_lwp_tree);
		pmap_setlwpvm(lp, newvm);
		if (adjrefs)
			vmspace_rel(oldvm);
	}
}

/*
 * Switch an lwp to another vmspace: its pcb's TTBR0, which
 * cpu_heavy_restore loads, and TTBR0 itself if it is the current lwp.
 */
void
pmap_setlwpvm(struct lwp *lp, struct vmspace *newvm)
{
	struct pcb *pcb;

	if (lp->lwp_vmspace == newvm)
		return;
	crit_enter();
	lp->lwp_vmspace = newvm;
	pcb = lp->lwp_thread->td_pcb;
	pcb->pcb_ttbr0 = vmspace_pmap(newvm)->pm_l0_paddr;
	if (curthread->td_lwp == lp)
		pmap_load_ttbr0(pcb->pcb_ttbr0);
	crit_exit();
}

/*
 * Set page memory attribute.
 */
void
pmap_page_set_memattr(struct vm_page *m __unused, vm_memattr_t ma __unused)
{
}

/*
 * Kernel virtual to machine page.
 *
 * Given a kernel virtual address, return the vm_page_t for the
 * physical page backing that address. This is used by the slab
 * allocator to track page usage (ku_pagecnt).
 *
 * Returns NULL if the address is not mapped or not backed by a
 * managed page.
 */
vm_page_t
pmap_kvtom(vm_offset_t va)
{
	pt_entry_t *ptep;
	pt_entry_t pte;
	vm_paddr_t pa;

	/* Get PTE for this VA */
	ptep = pmap_pte(kernel_pmap, va);
	if (ptep == NULL)
		return (NULL);

	pte = *ptep;
	if ((pte & ATTR_DESCR_VALID) == 0)
		return (NULL);

	/* Extract physical address from PTE */
	pa = pte & ATTR_ADDR;

	/* Convert to vm_page_t */
	return (PHYS_TO_VM_PAGE(pa));
}

/*
 * Scan pages.
 */
void
pmap_pgscan(struct pmap_pgscan_info *info __unused)
{
}

/*
 * Fault page quick.
 */
struct vm_page *
pmap_fault_page_quick(pmap_t pmap __unused, vm_offset_t va __unused,
    vm_prot_t prot __unused, int *busyp)
{
	if (busyp)
		*busyp = 0;
	return (NULL);
}

/*
 * Check if address is in globaldata space.
 */
int
is_globaldata_space(vm_offset_t addr __unused, vm_offset_t size __unused)
{
	return (0);
}

/*
 * Initialize protection codes.
 *
 * This pre-computes PTE bits for each possible VM_PROT_* combination.
 */
static void
pmap_init_protection_codes(void)
{
	uint64_t *kp = protection_codes_default;
	int prot;

	for (prot = 0; prot < PROTECTION_CODES_SIZE; prot++) {
		*kp = 0;

		/* ARM64: AP[2]=1 means read-only, AP[2]=0 means read-write */
		if (!(prot & VM_PROT_WRITE))
			*kp |= ATTR_S1_AP(ATTR_S1_AP_RO);

		/* XN bit for non-executable */
		if (!(prot & VM_PROT_EXECUTE))
			*kp |= ATTR_S1_XN;

		kp++;
	}

	bcopy(protection_codes_default, kernel_pmap->protection_codes,
	      sizeof(protection_codes_default));
}

/*
 * Bootstrap the pmap module.
 *
 * This is called early in arm64_init() to set up the kernel pmap
 * before any VM operations that need pmap_enter()/pmap_kenter().
 *
 * Note: By this point, arm64_pmap_bootstrap() has already set up new
 * page tables and arm64_ttbr1_switch() has switched TTBR1 to use them.
 * We read TTBR1_EL1 to get the actual L0 table address.
 */
void
pmap_bootstrap(void)
{
	uint64_t ttbr1;

	/* Read current TTBR1_EL1 to get the active L0 table physical address */
	__asm __volatile("mrs %0, ttbr1_el1" : "=r"(ttbr1));

	/*
	 * Set up kernel_pmap to use the current TTBR1 page tables.
	 * The L0 table is at the physical address in TTBR1_EL1.
	 * We access it via DMAP.
	 */
	kernel_pmap->pm_l0_paddr = ttbr1 & ~0xfffUL;  /* Mask off ASID bits */
	kernel_pmap->pm_l0 = (pd_entry_t *)PHYS_TO_DMAP(kernel_pmap->pm_l0_paddr);

	/* Copy default bit mappings */
	bcopy(pmap_bits_default, kernel_pmap->pmap_bits,
	      sizeof(pmap_bits_default));
	bcopy(pmap_cache_bits_default, kernel_pmap->pmap_cache_bits_pte,
	      sizeof(pmap_cache_bits_default));

	/* Initialize protection codes */
	pmap_init_protection_codes();
}

/*
 * Reuse the direct map where possible.  PCI ECAM and BARs can live
 * above RAM, so map those ranges into kernel VA on demand.
 */
void *
pmap_mapdev(vm_paddr_t pa, vm_size_t size)
{
	return (pmap_mapdev_attr(pa, size, MAIR_IDX_DEVICE_nGnRnE));
}

void *
pmap_mapdev_attr(vm_paddr_t pa, vm_size_t size, int mode)
{
	static const uint8_t pa_bits[] = { 32, 36, 40, 42, 44, 48 };
	vm_offset_t va, offset;
	vm_paddr_t limit;
	pt_entry_t attrs;
	uint64_t tcr;

	if (size == 0 || (unsigned)mode > MAIR_IDX_DEVICE_nGnRE)
		return (NULL);
	if (PHYS_IN_DMAP(pa) && size <= dmap_phys_max - pa)
		return ((void *)PHYS_TO_DMAP(pa));

	__asm __volatile("mrs %0, tcr_el1" : "=r" (tcr));
	limit = 1UL << pa_bits[(tcr >> 32) & 7];
	if (pa >= limit || size > limit - pa)
		return (NULL);

	offset = pa & PAGE_MASK;
	size = round_page(offset + size);
	va = kmem_alloc_nofault(kernel_map, size, VM_SUBSYS_MAPDEV, PAGE_SIZE);
	if (va == 0)
		return (NULL);

	attrs = L3_PAGE | ATTR_AF | ATTR_SH(ATTR_SH_IS) | ATTR_S1_XN |
	    kernel_pmap->pmap_cache_bits_pte[mode];
	pa = trunc_page(pa);
	for (vm_offset_t i = 0; i < size; i += PAGE_SIZE)
		*pmap_vtopte(kernel_pmap, va + i) = (pa + i) | attrs;
	__asm __volatile("dsb ishst; isb" ::: "memory");
	return ((void *)(va + offset));
}

void *
pmap_mapdev_uncacheable(vm_paddr_t pa, vm_size_t size)
{
	return (pmap_mapdev(pa, size));
}

void
pmap_unmapdev(vm_offset_t va, vm_size_t size)
{
	if (VIRT_IN_DMAP(va))
		return;
	size = round_page((va & PAGE_MASK) + size);
	va = trunc_page(va);
	pmap_qremove(va, size >> PAGE_SHIFT);
	kmem_free(kernel_map, va, size);
}
