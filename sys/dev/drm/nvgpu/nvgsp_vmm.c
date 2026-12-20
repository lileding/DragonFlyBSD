/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 *
 * NVIDIA GSP VMM and userspace GMMU page-table backend.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/lock.h>
#include <vm/vm.h>
#include <vm/vm_extern.h>
#include <vm/pmap.h>

#include "nvgpu_bo.h"
#include "nvgpu_debug.h"
#include "nvgsp_priv.h"
#include "nvgsp_rm.h"
#include "nvgsp_vmm.h"

#include <linux/ktime.h>

static MALLOC_DEFINE(M_NVGSP_VMM, "nvgsp_vmm", "nvgsp GMMU page tables");

static uint64_t
nvgsp_vmm_profile_now_us(struct nvgsp_state *sc)
{
	if (sc == NULL)
		return (0);
	return ((uint64_t)ktime_to_us(ktime_get()));
}

static void
nvgsp_vmm_profile_add_us(struct nvgsp_state *sc, uint64_t *total,
    uint64_t start_us)
{
	uint64_t end_us;

	if (sc == NULL || start_us == 0)
		return;

	end_us = nvgsp_vmm_profile_now_us(sc);
	if (end_us >= start_us)
		*total += end_us - start_us;
}

/* The fixed split — both endpoints are documented in
 * Linux nouveau rm/r535/nvrm/vmm.h:
 *   SPLIT_VAS_SERVER_RM_MANAGED_VA_START  0x100000000  (4 GiB)
 *   SPLIT_VAS_SERVER_RM_MANAGED_VA_SIZE       0x20000000 (512 MiB)
 */
/* gp100 PDE encoding:
 *   bits [2:1] aperture (1=VRAM, 2=SYS_COH, 3=SYS_NCOH)
 *   bit  [3]   VOL (set for SYS_COH)
 *   bits [39:4] (paddr >> 4)
 *   Non-zero aperture = PDE valid.
 */
#define NVGSP_PDE_APERTURE_SYS_COH	(2ULL << 1)


/* NV90F1_CTRL_CMD_VASPACE_COPY_SERVER_RESERVED_PDES — params from
 * Linux nouveau rm/r535/nvrm/vmm.h. Up to GMMU_FMT_MAX_LEVELS=6
 * level entries. We use 3 (PD3, PD2, PD1). */
#define NV90F1_CTRL_CMD_VASPACE_COPY_SERVER_RESERVED_PDES	0x90f10106U
#define TURING_USERMODE_A	0x0000c461u
#define NVGSP_RM_USERMODE	0xc4610000u
#define NV0080_CTRL_CMD_DMA_SET_PAGE_DIRECTORY	0x00801813u
#define NV0080_CTRL_CMD_DMA_UNSET_PAGE_DIRECTORY	0x00801814u
#define NVGSP_VASPACE_FLAG_IS_EXTERNALLY_OWNED	(1u << 3)
#define NVGSP_DMA_SET_PDB_FLAGS_APERTURE_VIDMEM	0u
/* aperture values for NV90F1_CTRL_..._PDES levels[i].aperture
 * (RPC enum, NOT the PDE-encoding bits). r535/nvrm/vmm.h: same as
 * GMMU_APERTURE enum values without the shift. */
#define NV_COPY_PDE_APERTURE_INVALID	0
#define NV_COPY_PDE_APERTURE_VIDMEM	1
#define NV_COPY_PDE_APERTURE_SYS_COH	2
#define NV_COPY_PDE_APERTURE_SYS_NCOH	3

struct NV90F1_CTRL_VASPACE_COPY_SERVER_RESERVED_PDES_LEVEL {
	uint64_t physAddress;
	uint64_t size;		/* bytes occupied at this level */
	uint32_t aperture;
	uint32_t pageShift;
};
struct NV90F1_CTRL_VASPACE_COPY_SERVER_RESERVED_PDES_PARAMS {
	uint32_t hSubDevice;	/* 0 -> use subDeviceId */
	uint32_t subDeviceId;
	uint64_t pageSize;
	uint64_t virtAddrLo;
	uint64_t virtAddrHi;
	uint32_t numLevelsToCopy;
	uint8_t  _pad[4];
	struct NV90F1_CTRL_VASPACE_COPY_SERVER_RESERVED_PDES_LEVEL levels[6];
};

struct nvgsp_vaspace_params {
	uint32_t index;
	int32_t flags;
	uint64_t vaSize;
	uint64_t vaStartInternal;
	uint64_t vaLimitInternal;
	uint32_t bigPageSize;
	uint8_t pad[4];
	uint64_t vaBase;
};

struct nvgsp_dma_set_page_directory_params {
	uint64_t phys_address;
	uint32_t num_entries;
	uint32_t flags;
	uint32_t h_vaspace;
	uint32_t chid;
	uint32_t subdevice_id;
	uint32_t pasid;
};

struct nvgsp_dma_unset_page_directory_params {
	uint32_t h_vaspace;
	uint32_t subdevice_id;
};

static int
nvgsp_vmm_pt_alloc(struct nvgsp_state *sc, struct nvgsp_vmm_pt *pt)
{
	return (nvgsp_bar_alloc_bar1_page_kind(sc, &pt->page,
	    NVGSP_VRAM_VMM_PT, pt));
}

static void
nvgsp_vmm_pt_free(struct nvgsp_state *sc, struct nvgsp_vmm_pt *pt)
{
	nvgsp_bar_free_bar1_page(sc, &pt->page);
}

static void
nvgsp_vmm_zero_bar1_page(struct nvgsp_state *sc, const struct nvgsp_bar1_page *p)
{
	nvgsp_bar_set_bar1_region64(sc, p->bar1_gva, 0,
	    NVGSP_GMMU_PT_PAGE_SIZE / sizeof(uint64_t));
	nvgsp_bar_flush_bar1(sc);
}

static void
nvgsp_vmm_pd0_write_slot(struct nvgsp_state *sc,
    const struct nvgsp_vmm_pd0 *pd0, uint32_t pd0_idx,
    uint64_t big_pde, uint64_t small_pde)
{
	nvgsp_bar_wr64_bar1(sc, pd0->page.bar1_gva + (pd0_idx * 2 + 0) * 8,
	    big_pde);
	nvgsp_bar_wr64_bar1(sc, pd0->page.bar1_gva + (pd0_idx * 2 + 1) * 8,
	    small_pde);
}

/*
 * nvgsp_vmm_pd0_mark_slot_state()
 *
 * Ownership:
 *   Borrows pd0 and updates only the software state for one PD0 slot.  The
 *   helper does not own or release the child PT or mapped BO backing.
 *
 * Lifetime:
 *   The recorded state must describe the hardware PD0 slot written by the
 *   caller in the same commit section.  The pd0 object must remain linked
 *   until all non-empty slot states are cleared.
 *
 * Threading:
 *   Callers hold vmm->tok.  This is the single accounting point for PD0 child
 *   table, 2 MiB valid leaf, and 2 MiB sparse leaf ownership.
 */
static void
nvgsp_vmm_pd0_mark_slot_state(struct nvgsp_vmm_pd0 *pd0,
    uint32_t pd0_idx, enum nvgsp_vmm_pd0_slot_state new_state)
{
	enum nvgsp_vmm_pd0_slot_state old_state;

	old_state = pd0->slot_state[pd0_idx];
	if (old_state == new_state)
		return;

	switch (old_state) {
	case NVGSP_VMM_PD0_SLOT_CHILD:
		if (pd0->refcount > 0)
			pd0->refcount--;
		break;
	case NVGSP_VMM_PD0_SLOT_VALID_2M:
		if (pd0->valid_2m_count > 0)
			pd0->valid_2m_count--;
		break;
	case NVGSP_VMM_PD0_SLOT_SPARSE_2M:
		if (pd0->sparse_2m_count > 0)
			pd0->sparse_2m_count--;
		break;
	default:
		break;
	}

	pd0->slot_state[pd0_idx] = (uint8_t)new_state;

	switch (new_state) {
	case NVGSP_VMM_PD0_SLOT_CHILD:
		pd0->refcount++;
		break;
	case NVGSP_VMM_PD0_SLOT_VALID_2M:
		pd0->valid_2m_count++;
		break;
	case NVGSP_VMM_PD0_SLOT_SPARSE_2M:
		pd0->sparse_2m_count++;
		break;
	default:
		break;
	}
}

static int
nvgsp_vmm_pd0_has_live_slot(const struct nvgsp_vmm_pd0 *pd0)
{
	return (pd0->refcount != 0 || pd0->valid_2m_count != 0 ||
	    pd0->sparse_2m_count != 0);
}

static void
nvgsp_vmm_pd0_write_child_slot(struct nvgsp_state *sc,
    struct nvgsp_vmm_pd0 *pd0, uint32_t pd0_idx, uint64_t big_pde,
    uint64_t small_pde)
{
	nvgsp_vmm_pd0_mark_slot_state(pd0, pd0_idx,
	    NVGSP_VMM_PD0_SLOT_CHILD);
	nvgsp_vmm_pd0_write_slot(sc, pd0, pd0_idx, big_pde, small_pde);
}

static void
nvgsp_vmm_pd0_write_empty_slot(struct nvgsp_state *sc,
    struct nvgsp_vmm_pd0 *pd0, uint32_t pd0_idx)
{
	nvgsp_vmm_pd0_mark_slot_state(pd0, pd0_idx,
	    NVGSP_VMM_PD0_SLOT_EMPTY);
	nvgsp_vmm_pd0_write_slot(sc, pd0, pd0_idx, 0, 0);
}

static void
nvgsp_vmm_pd0_write_valid_2m_slot(struct nvgsp_state *sc,
    struct nvgsp_vmm_pd0 *pd0, uint32_t pd0_idx, uint64_t pte)
{
	nvgsp_vmm_pd0_mark_slot_state(pd0, pd0_idx,
	    NVGSP_VMM_PD0_SLOT_VALID_2M);
	nvgsp_vmm_pd0_write_slot(sc, pd0, pd0_idx, pte, 0);
}

static void
nvgsp_vmm_pd0_write_sparse_2m_slot(struct nvgsp_state *sc,
    struct nvgsp_vmm_pd0 *pd0, uint32_t pd0_idx, uint64_t pde)
{
	nvgsp_vmm_pd0_mark_slot_state(pd0, pd0_idx,
	    NVGSP_VMM_PD0_SLOT_SPARSE_2M);
	nvgsp_vmm_pd0_write_slot(sc, pd0, pd0_idx, pde, 0);
}

static struct nvgsp_bar1_page *
nvgsp_vmm_pd1_base_page(struct nvgsp_vmm *vmm, uint32_t pd2_idx)
{
	struct nvgsp_state *sc = vmm->gsp;
	struct nvgsp_vmm_pd1 *pd1;
	int err;

	if (pd2_idx == 0)
		return (&vmm->pt[2].page);

	LIST_FOREACH(pd1, &vmm->user_pd1_pages, link) {
		if (pd1->pd2_idx == pd2_idx)
			return (&pd1->page);
	}

	pd1 = kmalloc(sizeof(*pd1), M_NVGSP_VMM, M_WAITOK | M_ZERO);
	pd1->pd2_idx = pd2_idx;
	err = nvgsp_bar_alloc_bar1_page_kind(sc, &pd1->page,
	    NVGSP_VRAM_VMM_PT, pd1);
	if (err != 0) {
		_kfree(pd1, M_NVGSP_VMM);
		return (NULL);
	}

	nvgsp_vmm_zero_bar1_page(sc, &pd1->page);
	nvgsp_bar_wr64_bar1(sc, vmm->pt[1].page.bar1_gva + pd2_idx * 8,
	    nvgsp_pde_to_vram(pd1->page.vram_paddr));
	nvgsp_bar_flush_bar1(sc);
	LIST_INSERT_HEAD(&vmm->user_pd1_pages, pd1, link);
	return (&pd1->page);
}

static void
nvgsp_vmm_invalidate(struct nvgsp_vmm *vmm)
{
	struct nvgsp_state *sc = vmm->gsp;
	uint64_t pdb = vmm->pt[0].page.vram_paddr;
	uint32_t trig_rb = 0xffffffffu;

	/* Match nouveau tu102_vmm_flush(): target this VMM root PDB and
	 * invalidate all pages. BAR1/BAR2 have their own ALL_PDB path. */
	nvgsp_wr32(sc, 0xb830a0, (uint32_t)(pdb >> 8));
	nvgsp_wr32(sc, 0xb830a4, 0x00000000u);
	nvgsp_wr32(sc, 0xb830b0, 0x80000000u | 0x00000001u);
	for (int spin = 0; spin < 200000; spin++) {
		trig_rb = nvgsp_rd32(sc, 0xb830b0);
		if ((trig_rb & 0x80000000u) == 0)
			break;
		DELAY(10);
	}
	if ((trig_rb & 0x80000000u) != 0) {
		nvgpu_log(NVGPU_LOG_DEBUG,
		    "gsp_vmm: invalidate timeout pdb=0x%llx trig=0x%08x\n",
		    (unsigned long long)pdb, trig_rb);
	}
}

void
nvgsp_vmm_begin_update(struct nvgsp_vmm *vmm)
{
	lwkt_gettoken(&vmm->gsp->gsp_tok);
}

void
nvgsp_vmm_end_update(struct nvgsp_vmm *vmm)
{
	lwkt_reltoken(&vmm->gsp->gsp_tok);
}

static uint32_t
nvgsp_vmm_pd0_hash(uint32_t pd2_idx, uint32_t pd1_idx)
{
	uint32_t hash;

	hash = pd2_idx * 2654435761U;
	hash ^= pd1_idx * 2246822519U;
	return (hash & (NVGSP_VMM_PD0_HASH_SIZE - 1));
}

static uint32_t
nvgsp_vmm_user_pt_hash(uint32_t pd2_idx, uint32_t pd1_idx,
    uint32_t pd0_idx)
{
	uint32_t hash;

	hash = pd2_idx * 2654435761U;
	hash ^= pd1_idx * 2246822519U;
	hash ^= pd0_idx * 3266489917U;
	return (hash & (NVGSP_VMM_USER_PT_HASH_SIZE - 1));
}

/*
 * nvgsp_vmm_*_lookup helpers
 *
 * Ownership:
 *   The lookup buckets borrow PD0/PT objects owned by user_pd0_pages and
 *   user_pt_pages.  They do not own memory and must be unlinked before the
 *   corresponding owner list node is freed.
 *
 * Lifetime:
 *   Objects are inserted only after their page-table storage and PDEs have
 *   been initialized.  A successful lookup therefore means the hardware PDE
 *   chain already exists and must not be rewritten just to reuse the PT.
 *
 * Threading:
 *   Callers hold vmm->tok.  The buckets are only an index for the same
 *   per-VMM page table state protected by that token.
 */
static struct nvgsp_vmm_pd0 *
nvgsp_vmm_pd0_find(struct nvgsp_vmm *vmm, uint32_t pd2_idx,
    uint32_t pd1_idx)
{
	struct nvgsp_vmm_pd0 *pd0;
	uint32_t bucket;

	bucket = nvgsp_vmm_pd0_hash(pd2_idx, pd1_idx);
	LIST_FOREACH(pd0, &vmm->user_pd0_lookup[bucket], lookup_link) {
		if (pd0->pd2_idx == pd2_idx && pd0->pd1_idx == pd1_idx)
			return (pd0);
	}
	return (NULL);
}

static void
nvgsp_vmm_pd0_lookup_insert(struct nvgsp_vmm *vmm,
    struct nvgsp_vmm_pd0 *pd0)
{
	uint32_t bucket;

	bucket = nvgsp_vmm_pd0_hash(pd0->pd2_idx, pd0->pd1_idx);
	LIST_INSERT_HEAD(&vmm->user_pd0_lookup[bucket], pd0, lookup_link);
}

static int
nvgsp_vmm_pd0_get(struct nvgsp_vmm *vmm, uint32_t pd2_idx,
    uint32_t pd1_idx,
    struct nvgsp_vmm_pd0 **ppd0)
{
	struct nvgsp_state *sc = vmm->gsp;
	struct nvgsp_bar1_page *pd1_page;
	struct nvgsp_vmm_pd0 *pd0;
	int err;

	pd0 = nvgsp_vmm_pd0_find(vmm, pd2_idx, pd1_idx);
	if (pd0 != NULL) {
		*ppd0 = pd0;
		return (0);
	}

	pd1_page = nvgsp_vmm_pd1_base_page(vmm, pd2_idx);
	if (pd1_page == NULL)
		return (ENOMEM);

	pd0 = kmalloc(sizeof(*pd0), M_NVGSP_VMM, M_WAITOK | M_ZERO);
	pd0->pd1_page = pd1_page;
	pd0->pd2_idx = pd2_idx;
	pd0->pd1_idx = pd1_idx;
	err = nvgsp_bar_alloc_bar1_page_kind(sc, &pd0->page,
	    NVGSP_VRAM_VMM_PT, pd0);
	if (err != 0) {
		_kfree(pd0, M_NVGSP_VMM);
		return (err);
	}

	nvgsp_vmm_zero_bar1_page(sc, &pd0->page);
	nvgsp_bar_wr64_bar1(sc, pd1_page->bar1_gva + pd1_idx * 8,
	    nvgsp_pde_to_vram(pd0->page.vram_paddr));
	nvgsp_bar_flush_bar1(sc);
	LIST_INSERT_HEAD(&vmm->user_pd0_pages, pd0, link);
	nvgsp_vmm_pd0_lookup_insert(vmm, pd0);
	*ppd0 = pd0;
	return (0);
}

static struct nvgsp_vmm_user_pt *
nvgsp_vmm_user_pt_find(struct nvgsp_vmm *vmm, uint32_t pd2_idx,
    uint32_t pd1_idx, uint32_t pd0_idx)
{
	struct nvgsp_vmm_user_pt *pt;
	uint32_t bucket;

	bucket = nvgsp_vmm_user_pt_hash(pd2_idx, pd1_idx, pd0_idx);
	LIST_FOREACH(pt, &vmm->user_pt_lookup[bucket], lookup_link) {
		if (pt->pd2_idx == pd2_idx && pt->pd1_idx == pd1_idx &&
		    pt->pd0_idx == pd0_idx)
			return (pt);
	}
	return (NULL);
}

static void
nvgsp_vmm_user_pt_lookup_insert(struct nvgsp_vmm *vmm,
    struct nvgsp_vmm_user_pt *pt)
{
	uint32_t bucket;

	bucket = nvgsp_vmm_user_pt_hash(pt->pd2_idx, pt->pd1_idx,
	    pt->pd0_idx);
	LIST_INSERT_HEAD(&vmm->user_pt_lookup[bucket], pt, lookup_link);
}

/*
 * nvgsp_vmm_inject_user_pt_alloc_failure()
 *
 * Ownership:
 *   Borrows vmm and sc.  The function only consumes the debug one-shot counter
 *   and records the VA that would have needed a new user PT.
 *
 * Lifetime:
 *   Called after lookup proves the user PT is absent, but before allocating or
 *   publishing any parent/leaf page-table storage.  A non-zero return therefore
 *   leaves the VM's page-table object lifetime graph unchanged.
 *
 * Threading:
 *   The caller holds vmm->tok.  The debug counter is per-device and intended for
 *   single-probe fault injection; normal paths leave it at zero.
 */
static int
nvgsp_vmm_inject_user_pt_alloc_failure(struct nvgsp_vmm *vmm,
    uint64_t va)
{
	if (vmm->pt_alloc_fail_after <= 0)
		return (0);
	if (vmm->pt_alloc_fail_after > 1) {
		vmm->pt_alloc_fail_after--;
		return (0);
	}

	vmm->pt_alloc_fail_after = 0;
	vmm->pt_alloc_fail_count++;
	vmm->pt_alloc_fail_last_va = va;
	return (ENOMEM);
}

static int
nvgsp_vmm_user_pt_get(struct nvgsp_vmm *vmm, uint64_t va,
    struct nvgsp_vmm_user_pt **ppt)
{
	struct nvgsp_state *sc = vmm->gsp;
	struct nvgsp_vmm_user_pt *pt;
	struct nvgsp_vmm_pd0 *pd0;
	uint32_t pd2_idx, pd1_idx, pd0_idx;
	int err;

	pd2_idx = (uint32_t)((va >> NVGSP_GMMU_PD2_SHIFT) &
	    (NVGSP_GMMU_PD2_ENTRIES - 1));
	pd1_idx = (uint32_t)((va >> NVGSP_GMMU_PD1_SHIFT) &
	    (NVGSP_GMMU_PD1_ENTRIES - 1));
	pd0_idx = (uint32_t)((va >> NVGSP_GMMU_PD0_SHIFT) &
	    (NVGSP_GMMU_PD0_ENTRIES - 1));

	pt = nvgsp_vmm_user_pt_find(vmm, pd2_idx, pd1_idx, pd0_idx);
	if (pt != NULL) {
		*ppt = pt;
		return (0);
	}

	err = nvgsp_vmm_inject_user_pt_alloc_failure(vmm, va);
	if (err != 0)
		return (err);

	err = nvgsp_vmm_pd0_get(vmm, pd2_idx, pd1_idx, &pd0);
	if (err != 0)
		return (err);
	if (pd0->slot_state[pd0_idx] == NVGSP_VMM_PD0_SLOT_CHILD)
		return (EIO);
	if (pd0->slot_state[pd0_idx] != NVGSP_VMM_PD0_SLOT_EMPTY)
		return (EBUSY);

	pt = kmalloc(sizeof(*pt), M_NVGSP_VMM, M_WAITOK | M_ZERO);
	pt->pd0 = pd0;
	pt->pd2_idx = pd2_idx;
	pt->pd1_idx = pd1_idx;
	pt->pd0_idx = pd0_idx;
	pt->valid_pte_count = 0;
	pt->valid_lpte_count = 0;
	pt->sparse_pte_count = 0;

	err = nvgsp_bar_alloc_bar1_page_kind(sc, &pt->lpt,
	    NVGSP_VRAM_VMM_PT, pt);
	if (err != 0)
		goto fail;
	err = nvgsp_bar_alloc_bar1_page_kind(sc, &pt->spt,
	    NVGSP_VRAM_VMM_PT, pt);
	if (err != 0)
		goto fail;

	nvgsp_vmm_zero_bar1_page(sc, &pt->lpt);
	nvgsp_vmm_zero_bar1_page(sc, &pt->spt);

	/* PD1 owns one shared PD0 page. Each PD0 entry gets its own dual
	 * BIG/SMALL PDE pair, so mappings in the same 512 MiB range do not
	 * overwrite earlier PD0 entries. */
	nvgsp_vmm_pd0_write_child_slot(sc, pd0, pd0_idx,
	    nvgsp_pde_to_vram(pt->lpt.vram_paddr),
	    nvgsp_pde_to_vram(pt->spt.vram_paddr));
	nvgsp_bar_flush_bar1(sc);

	LIST_INSERT_HEAD(&vmm->user_pt_pages, pt, link);
	nvgsp_vmm_user_pt_lookup_insert(vmm, pt);
	*ppt = pt;
	return (0);

fail:
	if (pt->spt.vram_paddr != 0)
		nvgsp_bar_free_bar1_page(sc, &pt->spt);
	if (pt->lpt.vram_paddr != 0)
		nvgsp_bar_free_bar1_page(sc, &pt->lpt);
	_kfree(pt, M_NVGSP_VMM);
	return (err);
}

static uint32_t
nvgsp_vmm_spt_idx(uint64_t va)
{
	return ((uint32_t)((va >> NVGSP_GMMU_SPT_SHIFT) &
	    (NVGSP_GMMU_SPT_ENTRIES - 1)));
}

static uint32_t
nvgsp_vmm_lpt_idx(uint64_t va)
{
	return ((uint32_t)((va >> NVGSP_GMMU_LPT_SHIFT) &
	    (NVGSP_GMMU_LPT_ENTRIES - 1)));
}

static uint32_t
nvgsp_vmm_page_shift_bucket(uint8_t page_shift)
{
	switch (page_shift) {
	case NVGSP_GMMU_SPT_SHIFT:
		return (NVGSP_VMM_PAGE_SHIFT_4K);
	case NVGSP_GMMU_LPT_SHIFT:
		return (NVGSP_VMM_PAGE_SHIFT_64K);
	case NVGSP_GMMU_PD0_SHIFT:
		return (NVGSP_VMM_PAGE_SHIFT_2M);
	default:
		return (NVGSP_VMM_PAGE_SHIFT_4K);
	}
}

static int
nvgsp_vmm_spt_mask_test(const uint64_t *mask, uint32_t spt_idx)
{
	return ((mask[spt_idx >> 6] & (1ULL << (spt_idx & 63))) != 0);
}

static void
nvgsp_vmm_spt_mask_set(uint64_t *mask, uint32_t spt_idx)
{
	mask[spt_idx >> 6] |= 1ULL << (spt_idx & 63);
}

static void
nvgsp_vmm_spt_mask_clear(uint64_t *mask, uint32_t spt_idx)
{
	mask[spt_idx >> 6] &= ~(1ULL << (spt_idx & 63));
}

/*
 * nvgsp_vmm_pt_check_promote_64k()
 *
 * Ownership:
 *   Borrows one linked userspace PT and checks only software leaf-state.  It
 *   does not write BAR1, allocate page tables, or mutate refcounts.
 *
 * Lifetime:
 *   The result is valid while vmm->tok and VM remap serialization keep the PT
 *   linked and unchanged.  A successful result means the requested LPT slots
 *   are empty and every covered SPT leaf is a valid non-sparse mapping.
 *
 * Threading:
 *   Caller holds vmm->tok.  This is the read-only preflight half of
 *   4 KiB -> 64 KiB promotion; the paired commit may then clear the lower
 *   SPT leaves and install LPT leaves without discovering a semantic conflict.
 */
static int
nvgsp_vmm_pt_check_promote_64k(const struct nvgsp_vmm_user_pt *pt,
    uint32_t lpt_idx, uint32_t count)
{
	for (uint32_t i = 0; i < count; i++) {
		uint32_t cur_lpt = lpt_idx + i;
		uint32_t bit = 1U << cur_lpt;
		uint32_t spt_start = cur_lpt * NVGSP_GMMU_LPT_SPTE_COUNT;

		if ((pt->valid_lpt_mask & bit) != 0 ||
		    (pt->sparse_lpt_mask & bit) != 0)
			return (EBUSY);
		for (uint32_t j = 0; j < NVGSP_GMMU_LPT_SPTE_COUNT; j++) {
			uint32_t spt_idx = spt_start + j;

			if (!nvgsp_vmm_spt_mask_test(pt->valid_spt_mask,
			    spt_idx) ||
			    nvgsp_vmm_spt_mask_test(pt->sparse_spt_mask,
			    spt_idx))
				return (EBUSY);
		}
	}
	return (0);
}

/*
 * nvgsp_vmm_spt_mark_state()
 *
 * Ownership:
 *   Borrows pt and updates only its software SPT leaf-state.  It does not
 *   write BAR1, allocate page-table pages, or acquire mapping ownership.
 *
 * Lifetime:
 *   The state describes the hardware PTE write that the caller performs in
 *   the same no-fail commit section.  The PT must remain linked until both the
 *   software state and hardware PTE write complete.
 *
 * Threading:
 *   Callers hold vmm->tok.  This helper is the single ref/unref authority for
 *   SPT valid/sparse counts, including bulk paths that do not read old PTEs.
 */
static void
nvgsp_vmm_spt_mark_state(struct nvgsp_vmm_user_pt *pt,
    uint32_t spt_idx, int new_valid, int new_sparse)
{
	int old_valid, old_sparse;

	if (new_valid)
		new_sparse = 0;
	old_valid = nvgsp_vmm_spt_mask_test(pt->valid_spt_mask, spt_idx);
	old_sparse = nvgsp_vmm_spt_mask_test(pt->sparse_spt_mask, spt_idx);

	if (new_valid) {
		nvgsp_vmm_spt_mask_set(pt->valid_spt_mask, spt_idx);
		nvgsp_vmm_spt_mask_clear(pt->sparse_spt_mask, spt_idx);
	} else {
		nvgsp_vmm_spt_mask_clear(pt->valid_spt_mask, spt_idx);
		if (new_sparse)
			nvgsp_vmm_spt_mask_set(pt->sparse_spt_mask,
			    spt_idx);
		else
			nvgsp_vmm_spt_mask_clear(pt->sparse_spt_mask,
			    spt_idx);
	}

	if (!old_valid && new_valid) {
		pt->valid_pte_count++;
	} else if (old_valid && !new_valid && pt->valid_pte_count > 0) {
		pt->valid_pte_count--;
	}
	if (!old_sparse && new_sparse) {
		pt->sparse_pte_count++;
	} else if (old_sparse && !new_sparse &&
	    pt->sparse_pte_count > 0) {
		pt->sparse_pte_count--;
	}
}

static void
nvgsp_vmm_spt_mark_range_state(struct nvgsp_vmm_user_pt *pt,
    uint32_t spt_idx, uint32_t count, int new_valid, int new_sparse)
{
	uint32_t i;

	for (i = 0; i < count; i++)
		nvgsp_vmm_spt_mark_state(pt, spt_idx + i, new_valid,
		    new_sparse);
}

static int
nvgsp_vmm_lpt_mask_test(const struct nvgsp_vmm_user_pt *pt,
    uint32_t lpt_idx)
{
	return ((pt->valid_lpt_mask & (1U << lpt_idx)) != 0);
}

/*
 * nvgsp_vmm_lpt_mark_state()
 *
 * Ownership:
 *   Borrows pt and updates only its software LPT leaf-state.  Hardware LPT
 *   writes are performed by the caller in the same commit section.
 *
 * Lifetime:
 *   The PT must remain linked until the paired software state and hardware
 *   BAR1 write complete.  The caller owns the final VMM flush boundary.
 *
 * Threading:
 *   Callers hold vmm->tok.  This helper is the single ref/unref authority for
 *   LPT valid/sparse counts.  Valid and sparse are mutually exclusive; invalid
 *   clears both.
 */
static void
nvgsp_vmm_lpt_mark_state(struct nvgsp_vmm_user_pt *pt,
    uint32_t lpt_idx, int new_valid, int new_sparse)
{
	int old_valid, old_sparse;
	uint32_t bit;

	if (new_valid)
		new_sparse = 0;
	old_valid = nvgsp_vmm_lpt_mask_test(pt, lpt_idx);
	old_sparse = (pt->sparse_lpt_mask & (1U << lpt_idx)) != 0;
	bit = 1U << lpt_idx;
	if (new_valid) {
		pt->valid_lpt_mask |= bit;
		pt->sparse_lpt_mask &= ~bit;
	} else {
		pt->valid_lpt_mask &= ~bit;
		if (new_sparse)
			pt->sparse_lpt_mask |= bit;
		else
			pt->sparse_lpt_mask &= ~bit;
	}

	if (!old_valid && new_valid) {
		pt->valid_lpte_count++;
	} else if (old_valid && !new_valid &&
	    pt->valid_lpte_count > 0) {
		pt->valid_lpte_count--;
	}
	if (!old_sparse && new_sparse) {
		pt->sparse_lpte_count++;
	} else if (old_sparse && !new_sparse &&
	    pt->sparse_lpte_count > 0) {
		pt->sparse_lpte_count--;
	}
}

static void
nvgsp_vmm_lpt_mark_range_state(struct nvgsp_vmm_user_pt *pt,
    uint32_t lpt_idx, uint32_t count, int new_valid, int new_sparse)
{
	uint32_t i;

	for (i = 0; i < count; i++)
		nvgsp_vmm_lpt_mark_state(pt, lpt_idx + i, new_valid,
		    new_sparse);
}

static void
nvgsp_vmm_mark_spt_from_pte(struct nvgsp_vmm_user_pt *pt,
    uint32_t spt_idx, uint64_t pte)
{
	uint64_t sparse_pte;

	sparse_pte = nvgsp_pte_to_sparse();
	nvgsp_vmm_spt_mark_state(pt, spt_idx,
	    pte != 0 && pte != sparse_pte, pte == sparse_pte);
}

static void
nvgsp_vmm_mark_spt_range_from_pte(struct nvgsp_vmm_user_pt *pt,
    uint32_t spt_idx, uint32_t count, uint64_t pte)
{
	uint64_t sparse_pte;

	sparse_pte = nvgsp_pte_to_sparse();
	nvgsp_vmm_spt_mark_range_state(pt, spt_idx, count,
	    pte != 0 && pte != sparse_pte, pte == sparse_pte);
}

enum nvgsp_vmm_clear_purpose {
	NVGSP_VMM_CLEAR_FINAL_INVALID = 0,
	NVGSP_VMM_CLEAR_CONFLICT,
};

static void nvgsp_vmm_note_bulk_write(struct nvgsp_vmm *vmm,
    uint8_t page_shift, uint64_t count);
static void nvgsp_vmm_note_bulk_clear(struct nvgsp_vmm *vmm,
    uint8_t page_shift, uint64_t count);
static void nvgsp_vmm_note_skip_clear(struct nvgsp_vmm *vmm,
    uint8_t page_shift, uint64_t count);
static void nvgsp_vmm_note_conflict_clear(struct nvgsp_vmm *vmm,
    uint8_t page_shift, uint64_t count);
static void nvgsp_vmm_note_final_clear(struct nvgsp_vmm *vmm,
    uint8_t page_shift, uint64_t count);
static void nvgsp_vmm_note_clear_by_purpose(struct nvgsp_vmm *vmm,
    enum nvgsp_vmm_clear_purpose purpose, uint8_t page_shift,
    uint64_t count);

/*
 * nvgsp_vmm_clear_lpt_range_purpose()
 *
 * Ownership:
 *   Borrows vmm and an already-owned user PT.  It does not allocate or free
 *   page-table pages and does not change the VM_BIND tracker.
 *
 * Lifetime:
 *   The PT must remain linked in vmm while the LPT entries are cleared.
 *   Callers must keep any higher-level binding state consistent with the
 *   cleared big-page coverage before publishing the final VMM flush.
 *
 * Threading:
 *   Callers hold vmm->tok.  The clear is a synchronous BAR1 write; the caller
 *   owns the final flush/TLB invalidate boundary.
 */
static void
nvgsp_vmm_clear_lpt_range_purpose(struct nvgsp_vmm *vmm,
    struct nvgsp_vmm_user_pt *pt, uint32_t lpt_idx, uint32_t count,
    enum nvgsp_vmm_clear_purpose purpose)
{
	struct nvgsp_state *sc = vmm->gsp;
	uint32_t cleared, end, cur;

	if (count == 0)
		return;
	end = lpt_idx + count;
	cleared = 0;
	cur = lpt_idx;
	while (cur < end) {
		uint32_t start, run;

		while (cur < end &&
		    (((pt->valid_lpt_mask | pt->sparse_lpt_mask) &
		    (1U << cur)) == 0))
			cur++;
		start = cur;
		while (cur < end &&
		    (((pt->valid_lpt_mask | pt->sparse_lpt_mask) &
		    (1U << cur)) != 0))
			cur++;
		run = cur - start;
		if (run == 0)
			continue;

		/* Software leaf-state is the fact source; skip empty LPT slots. */
		nvgsp_vmm_lpt_mark_range_state(pt, start, run, 0, 0);
		nvgsp_bar_set_bar1_region64(sc,
		    pt->lpt.bar1_gva + (uint64_t)start * 8, 0, run);
		vmm->stats.pte_fast_clear_count += run;
		vmm->stats.pte_fast_invalid_clear_count += run;
		nvgsp_vmm_note_bulk_clear(vmm, NVGSP_GMMU_LPT_SHIFT, run);
		vmm->stats.pte_leaf_clear_count[
		    nvgsp_vmm_page_shift_bucket(NVGSP_GMMU_LPT_SHIFT)] +=
		    run;
		nvgsp_vmm_note_clear_by_purpose(vmm, purpose,
		    NVGSP_GMMU_LPT_SHIFT, run);
		cleared += run;
	}
	if (count > cleared)
		nvgsp_vmm_note_skip_clear(vmm, NVGSP_GMMU_LPT_SHIFT,
		    count - cleared);
}

static void
nvgsp_vmm_clear_lpt_range(struct nvgsp_vmm *vmm,
    struct nvgsp_vmm_user_pt *pt, uint32_t lpt_idx, uint32_t count)
{
	nvgsp_vmm_clear_lpt_range_purpose(vmm, pt, lpt_idx, count,
	    NVGSP_VMM_CLEAR_CONFLICT);
}

static void
nvgsp_vmm_clear_lpt_for_spt_range_purpose(struct nvgsp_vmm *vmm,
    struct nvgsp_vmm_user_pt *pt, uint32_t spt_idx, uint32_t count,
    enum nvgsp_vmm_clear_purpose purpose)
{
	uint32_t lpt_start, lpt_end;

	if (count == 0)
		return;
	lpt_start = spt_idx / NVGSP_GMMU_LPT_SPTE_COUNT;
	lpt_end = (spt_idx + count + NVGSP_GMMU_LPT_SPTE_COUNT - 1) /
	    NVGSP_GMMU_LPT_SPTE_COUNT;
	nvgsp_vmm_clear_lpt_range_purpose(vmm, pt, lpt_start,
	    lpt_end - lpt_start, purpose);
}

static void
nvgsp_vmm_clear_lpt_for_spt_range(struct nvgsp_vmm *vmm,
    struct nvgsp_vmm_user_pt *pt, uint32_t spt_idx, uint32_t count)
{
	nvgsp_vmm_clear_lpt_for_spt_range_purpose(vmm, pt, spt_idx,
	    count, NVGSP_VMM_CLEAR_CONFLICT);
}

static int
nvgsp_vmm_write_pt_pte(struct nvgsp_vmm *vmm,
    struct nvgsp_vmm_user_pt *pt, uint64_t va, uint64_t pte)
{
	struct nvgsp_state *sc = vmm->gsp;
	uint32_t spt_idx;

	spt_idx = nvgsp_vmm_spt_idx(va);
	nvgsp_vmm_clear_lpt_for_spt_range(vmm, pt, spt_idx, 1);
	nvgsp_vmm_mark_spt_from_pte(pt, spt_idx, pte);
	nvgsp_bar_wr64_bar1(sc, pt->spt.bar1_gva + spt_idx * 8, pte);
	vmm->stats.pte_read_modify_write_count++;
	if (pte != 0 && pte != nvgsp_pte_to_sparse()) {
		vmm->stats.pte_leaf_write_count[
		    nvgsp_vmm_page_shift_bucket(NVGSP_GMMU_SPT_SHIFT)]++;
	} else {
		vmm->stats.pte_leaf_clear_count[
		    nvgsp_vmm_page_shift_bucket(NVGSP_GMMU_SPT_SHIFT)]++;
	}
	return (0);
}

static int
nvgsp_vmm_write_pte(struct nvgsp_vmm *vmm, uint64_t va, uint64_t pte)
{
	struct nvgsp_vmm_user_pt *pt;
	int err;

	err = nvgsp_vmm_user_pt_get(vmm, va, &pt);
	if (err != 0)
		return (err);
	return (nvgsp_vmm_write_pt_pte(vmm, pt, va, pte));
}

/*
 * nvgsp_vmm_write_new_valid_pt_pte()
 *
 * Ownership:
 *   Borrows vmm and an already-owned user PT. It does not allocate page-table
 *   pages or retain caller-owned mapping state.
 *
 * Lifetime:
 *   The PT must remain linked in vmm while this helper writes the PTE. Callers
 *   hold vmm->tok and pass an spt_idx within that PT.
 *
 * Threading:
 *   Writes one valid leaf PTE synchronously through BAR1. The caller owns the
 *   final flush/TLB invalidate boundary.
 */
static void
nvgsp_vmm_write_new_valid_pt_pte_raw(struct nvgsp_vmm *vmm,
    struct nvgsp_vmm_user_pt *pt, uint32_t spt_idx, uint64_t pte)
{
	struct nvgsp_state *sc = vmm->gsp;

	nvgsp_vmm_spt_mark_state(pt, spt_idx, 1, 0);
	nvgsp_bar_wr64_bar1(sc, pt->spt.bar1_gva + spt_idx * 8, pte);
	vmm->stats.pte_fast_write_count++;
	vmm->stats.pte_leaf_write_count[
	    nvgsp_vmm_page_shift_bucket(NVGSP_GMMU_SPT_SHIFT)]++;
}

static void
nvgsp_vmm_write_new_valid_pt_pte(struct nvgsp_vmm *vmm,
    struct nvgsp_vmm_user_pt *pt, uint32_t spt_idx, uint64_t pte)
{
	nvgsp_vmm_clear_lpt_for_spt_range(vmm, pt, spt_idx, 1);
	nvgsp_vmm_write_new_valid_pt_pte_raw(vmm, pt, spt_idx, pte);
}

/*
 * nvgsp_vmm_write_new_valid_pt_pte_linear()
 *
 * Ownership:
 *   Borrows vmm and an already-owned user PT. It does not allocate page-table
 *   pages or retain caller-owned mapping state.
 *
 * Lifetime:
 *   The PT must remain linked in vmm while this helper writes the PTE range.
 *   The written PTEs become visible to the GPU only after the caller performs
 *   the enclosing VMM flush/TLB invalidate.
 *
 * Threading:
 *   Writes valid leaf PTEs synchronously through BAR1. Callers hold vmm->tok
 *   and own the final flush/TLB invalidate boundary.
 */
static void
nvgsp_vmm_write_new_valid_pt_pte_linear(struct nvgsp_vmm *vmm,
    struct nvgsp_vmm_user_pt *pt, uint32_t spt_idx, uint64_t first_pte,
    uint64_t pte_step, uint32_t count)
{
	struct nvgsp_state *sc = vmm->gsp;

	if (count == 0)
		return;

	nvgsp_vmm_clear_lpt_for_spt_range(vmm, pt, spt_idx, count);
	nvgsp_vmm_spt_mark_range_state(pt, spt_idx, count, 1, 0);
	nvgsp_bar_write_bar1_linear_region64(sc,
	    pt->spt.bar1_gva + (uint64_t)spt_idx * 8, first_pte, pte_step,
	    count);
	vmm->stats.pte_fast_write_count += count;
	vmm->stats.pte_leaf_write_count[
	    nvgsp_vmm_page_shift_bucket(NVGSP_GMMU_SPT_SHIFT)] += count;
}

/*
 * nvgsp_vmm_write_new_valid_pt_pte_paddrs()
 *
 * Ownership:
 *   Borrows vmm, an already-owned user PT, and a caller-owned DMA paddr
 *   snapshot.  It does not allocate page-table storage or retain the paddr
 *   array after returning.
 *
 * Lifetime:
 *   paddrs must cover count 4 KiB leaves starting at spt_idx.  The PT remains
 *   owned by vmm and the written PTEs become visible only after the enclosing
 *   VM_BIND flush/TLB invalidate.
 *
 * Threading:
 *   Callers hold vmm->tok and own the surrounding VM_BIND serialization.  This
 *   helper performs synchronous BAR1 writes and batches software leaf-state
 *   updates for one prepared SPT chunk.
 */
static void
nvgsp_vmm_write_new_valid_pt_pte_paddrs(struct nvgsp_vmm *vmm,
    struct nvgsp_vmm_user_pt *pt, uint32_t spt_idx,
    const vm_paddr_t *paddrs, uint32_t count, uint64_t kind_bits)
{
	struct nvgsp_state *sc = vmm->gsp;
	const uint64_t pte_step = NVGSP_GMMU_PT_PAGE_SIZE >> NVGSP_PT_ADDR_SHIFT;
	uint32_t run_start;

	if (count == 0)
		return;

	nvgsp_vmm_clear_lpt_for_spt_range(vmm, pt, spt_idx, count);
	nvgsp_vmm_spt_mark_range_state(pt, spt_idx, count, 1, 0);
	for (run_start = 0; run_start < count;) {
		uint32_t run = 1;
		uint64_t first_paddr = (uint64_t)paddrs[run_start];
		uint64_t first_pte = nvgsp_pte_to_sysmem(first_paddr) |
		    kind_bits;

		while (run_start + run < count &&
		    (uint64_t)paddrs[run_start + run] ==
		    first_paddr + (uint64_t)run * NVGSP_GMMU_PT_PAGE_SIZE) {
			run++;
		}
		nvgsp_bar_write_bar1_linear_region64(sc,
		    pt->spt.bar1_gva +
		    (uint64_t)(spt_idx + run_start) * 8,
		    first_pte, pte_step, run);
		run_start += run;
	}
	vmm->stats.pte_fast_write_count += count;
	vmm->stats.pte_leaf_write_count[
	    nvgsp_vmm_page_shift_bucket(NVGSP_GMMU_SPT_SHIFT)] += count;
}

static int
nvgsp_vmm_write_new_valid_pte(struct nvgsp_vmm *vmm, uint64_t va,
    uint64_t pte)
{
	struct nvgsp_vmm_user_pt *pt;
	uint32_t spt_idx;
	int err;

	err = nvgsp_vmm_user_pt_get(vmm, va, &pt);
	if (err != 0)
		return (err);

	spt_idx = nvgsp_vmm_spt_idx(va);
	nvgsp_vmm_write_new_valid_pt_pte(vmm, pt, spt_idx, pte);
	return (0);
}

static uint32_t
nvgsp_vmm_spt_chunk_count(uint64_t va, uint64_t size)
{
	uint64_t remaining_pages = size / NVGSP_GMMU_PT_PAGE_SIZE;
	uint32_t spt_idx = nvgsp_vmm_spt_idx(va);

	return ((uint32_t)MIN(remaining_pages,
	    NVGSP_GMMU_SPT_ENTRIES - spt_idx));
}

static uint32_t
nvgsp_vmm_lpt_chunk_count(uint64_t va, uint64_t size)
{
	uint64_t remaining_pages = size / NVGSP_GMMU_LPT_PAGE_SIZE;
	uint32_t lpt_idx = nvgsp_vmm_lpt_idx(va);

	return ((uint32_t)MIN(remaining_pages,
	    NVGSP_GMMU_LPT_ENTRIES - lpt_idx));
}

static uint64_t
nvgsp_vmm_user_pt_chunk_size(uint64_t va, uint64_t size)
{
	uint64_t pt_offset;
	uint64_t pt_remaining;

	pt_offset = va & ((1ULL << NVGSP_GMMU_PD0_SHIFT) - 1);
	pt_remaining = (1ULL << NVGSP_GMMU_PD0_SHIFT) - pt_offset;
	return (MIN(size, pt_remaining));
}

static void
nvgsp_vmm_note_bulk_write(struct nvgsp_vmm *vmm, uint8_t page_shift,
    uint64_t count)
{
	uint32_t bucket;

	if (count == 0)
		return;
	bucket = nvgsp_vmm_page_shift_bucket(page_shift);
	vmm->stats.pte_bulk_write_count++;
	vmm->stats.pte_bulk_write_pages += count;
	vmm->stats.pte_write_batch_count[bucket]++;
}

static void
nvgsp_vmm_note_bulk_clear(struct nvgsp_vmm *vmm, uint8_t page_shift,
    uint64_t count)
{
	uint32_t bucket;

	if (count == 0)
		return;
	bucket = nvgsp_vmm_page_shift_bucket(page_shift);
	vmm->stats.pte_bulk_clear_count++;
	vmm->stats.pte_bulk_clear_pages += count;
	vmm->stats.pte_clear_batch_count[bucket]++;
}

static void
nvgsp_vmm_note_skip_clear(struct nvgsp_vmm *vmm, uint8_t page_shift,
    uint64_t count)
{
	uint32_t bucket;

	if (count == 0)
		return;
	bucket = nvgsp_vmm_page_shift_bucket(page_shift);
	vmm->stats.pte_skip_clear_count[bucket]++;
	vmm->stats.pte_skip_clear_pages[bucket] += count;
}

static void
nvgsp_vmm_note_conflict_clear(struct nvgsp_vmm *vmm, uint8_t page_shift,
    uint64_t count)
{
	uint32_t bucket;

	if (count == 0)
		return;
	bucket = nvgsp_vmm_page_shift_bucket(page_shift);
	vmm->stats.pte_conflict_clear_count[bucket]++;
	vmm->stats.pte_conflict_clear_pages[bucket] += count;
}

static void
nvgsp_vmm_note_final_clear(struct nvgsp_vmm *vmm, uint8_t page_shift,
    uint64_t count)
{
	uint32_t bucket;

	if (count == 0)
		return;
	bucket = nvgsp_vmm_page_shift_bucket(page_shift);
	vmm->stats.pte_final_clear_count[bucket]++;
	vmm->stats.pte_final_clear_pages[bucket] += count;
}

static void
nvgsp_vmm_note_clear_by_purpose(struct nvgsp_vmm *vmm,
    enum nvgsp_vmm_clear_purpose purpose, uint8_t page_shift,
    uint64_t count)
{
	if (purpose == NVGSP_VMM_CLEAR_CONFLICT)
		nvgsp_vmm_note_conflict_clear(vmm, page_shift, count);
	else
		nvgsp_vmm_note_final_clear(vmm, page_shift, count);
}

/*
 * nvgsp_vmm_ensure_pt_range()
 *
 * Ownership:
 *   Borrows vmm and ensures the host-owned page-table pages for the requested
 *   VA range exist.  It does not acquire ownership of caller data and does not
 *   install leaf PTEs.
 *
 * Lifetime:
 *   Allocated PT pages become part of vmm and live until the VMM destructor or
 *   later page-table reclamation.  The caller retains ownership of the range.
 *
 * Threading:
 *   Acquires vmm->tok internally.  Callers may already hold higher-level DRM or
 *   GSP serialization tokens.  This helper only prepares page-table storage; it
 *   does not publish a mapping and does not perform a final TLB invalidate.
 */
int
nvgsp_vmm_ensure_pt_range(struct nvgsp_vmm *vmm, uint64_t va,
    uint64_t size)
{
	struct nvgsp_vmm_user_pt *pt;
	uint64_t off;
	uint64_t chunk;
	int err;

	if ((va | size) & (NVGSP_GMMU_PT_PAGE_SIZE - 1))
		return (EINVAL);

	lwkt_gettoken(&vmm->tok);
	for (off = 0; off < size; off += chunk) {
		err = nvgsp_vmm_user_pt_get(vmm, va + off, &pt);
		if (err != 0) {
			lwkt_reltoken(&vmm->tok);
			return (err);
		}
		chunk = nvgsp_vmm_user_pt_chunk_size(va + off, size - off);
	}
	lwkt_reltoken(&vmm->tok);
	return (0);
}

/*
 * nvgsp_vmm_ensure_pd0_range()
 *
 * Ownership:
 *   Borrows vmm and ensures the parent PD0 pages for the requested 2 MiB
 *   prepared-writer range exist.  It does not create LPT/SPT child tables and
 *   does not install PD0 leaf state.
 *
 * Lifetime:
 *   Allocated PD0 pages become owned by vmm.  The target PD0 slots remain
 *   empty until a prepared writer installs valid/sparse state in commit.
 *
 * Threading:
 *   Acquires vmm->tok internally.  This is a prepare-stage helper for direct
 *   2 MiB valid MAP and large sparse paths; it may allocate PD0 storage, so
 *   callers must not use it from the no-fail VM_BIND commit section.
 */
int
nvgsp_vmm_ensure_pd0_range(struct nvgsp_vmm *vmm, uint64_t va,
    uint64_t size)
{
	struct nvgsp_vmm_pd0 *pd0;
	uint64_t page_size = 1ULL << NVGSP_GMMU_PD0_SHIFT;
	uint64_t off;
	int err;

	if ((va | size) & (page_size - 1))
		return (EINVAL);

	lwkt_gettoken(&vmm->tok);
	for (off = 0; off < size; off += page_size) {
		uint64_t cur = va + off;
		uint32_t pd2_idx, pd1_idx;

		pd2_idx = (uint32_t)((cur >> NVGSP_GMMU_PD2_SHIFT) &
		    (NVGSP_GMMU_PD2_ENTRIES - 1));
		pd1_idx = (uint32_t)((cur >> NVGSP_GMMU_PD1_SHIFT) &
		    (NVGSP_GMMU_PD1_ENTRIES - 1));
		err = nvgsp_vmm_pd0_get(vmm, pd2_idx, pd1_idx, &pd0);
		if (err != 0) {
			lwkt_reltoken(&vmm->tok);
			return (err);
		}
	}
	lwkt_reltoken(&vmm->tok);
	return (0);
}

static struct nvgsp_vmm_user_pt *
nvgsp_vmm_user_pt_find_va(struct nvgsp_vmm *vmm, uint64_t va);

/*
 * nvgsp_vmm_check_prepared_pt_range()
 *
 * Ownership:
 *   Borrows vmm and the caller-owned VA range.  It does not allocate page
 *   tables, write BAR1, retain pointers, or change leaf-state.
 *
 * Lifetime:
 *   The check proves that a later VM_BIND prepared writer can direct-lookup
 *   every PT or PD0 page it will touch for this range and page size.  The
 *   caller must keep VM remap serialization until the checked writer runs,
 *   otherwise another remap could reclaim the page-table storage.
 *
 * Threading:
 *   Acquires vmm->tok for the lookup walk.  This belongs to VM_BIND prepare /
 *   pre-commit validation and mirrors the prepared writer's lookup granularity.
 *   For 2 MiB PD0 sparse this validates parent PD0 slots, not child PTs.
 */
static int
nvgsp_vmm_check_prepared_pt_range_locked(struct nvgsp_vmm *vmm,
    uint64_t va, uint64_t size, uint8_t page_shift)
{
	uint64_t off;

	if (size == 0)
		return (0);
	if (page_shift == NVGSP_GMMU_SPT_SHIFT) {
		if ((va | size) & (NVGSP_GMMU_PT_PAGE_SIZE - 1))
			return (EINVAL);
	} else if (page_shift == NVGSP_GMMU_LPT_SHIFT) {
		if ((va | size) & (NVGSP_GMMU_LPT_PAGE_SIZE - 1))
			return (EINVAL);
	} else if (page_shift == NVGSP_GMMU_PD0_SHIFT) {
		if ((va | size) & ((1ULL << NVGSP_GMMU_PD0_SHIFT) - 1))
			return (EINVAL);
	} else {
		return (EINVAL);
	}

	for (off = 0; off < size;) {
		struct nvgsp_vmm_pd0 *pd0;
		struct nvgsp_vmm_user_pt *pt;
		uint64_t cur = va + off;
		uint32_t count, pd0_idx;

		if (page_shift == NVGSP_GMMU_PD0_SHIFT) {
			uint32_t pd2_idx, pd1_idx;

			pd2_idx = (uint32_t)((cur >> NVGSP_GMMU_PD2_SHIFT) &
			    (NVGSP_GMMU_PD2_ENTRIES - 1));
			pd1_idx = (uint32_t)((cur >> NVGSP_GMMU_PD1_SHIFT) &
			    (NVGSP_GMMU_PD1_ENTRIES - 1));
			pd0_idx = (uint32_t)((cur >> NVGSP_GMMU_PD0_SHIFT) &
			    (NVGSP_GMMU_PD0_ENTRIES - 1));
			pd0 = nvgsp_vmm_pd0_find(vmm, pd2_idx, pd1_idx);
			if (pd0 == NULL)
				return (ENOENT);
			if (pd0->slot_state[pd0_idx] ==
			    NVGSP_VMM_PD0_SLOT_CHILD)
				return (EBUSY);
			off += 1ULL << NVGSP_GMMU_PD0_SHIFT;
			continue;
		}

		pt = nvgsp_vmm_user_pt_find_va(vmm, cur);
		if (pt == NULL)
			return (ENOENT);
		if (page_shift == NVGSP_GMMU_LPT_SHIFT) {
			count = nvgsp_vmm_lpt_chunk_count(cur, size - off);
			off += (uint64_t)count * NVGSP_GMMU_LPT_PAGE_SIZE;
		} else {
			count = nvgsp_vmm_spt_chunk_count(cur, size - off);
			off += (uint64_t)count * NVGSP_GMMU_PT_PAGE_SIZE;
		}
	}
	return (0);
}

int
nvgsp_vmm_check_prepared_pt_range(struct nvgsp_vmm *vmm, uint64_t va,
    uint64_t size, uint8_t page_shift)
{
	int err;

	lwkt_gettoken(&vmm->tok);
	err = nvgsp_vmm_check_prepared_pt_range_locked(vmm, va, size,
	    page_shift);
	lwkt_reltoken(&vmm->tok);
	return (err);
}

static struct nvgsp_vmm_user_pt *
nvgsp_vmm_user_pt_find_va(struct nvgsp_vmm *vmm, uint64_t va)
{
	uint32_t pd2_idx = (uint32_t)((va >> NVGSP_GMMU_PD2_SHIFT) &
	    (NVGSP_GMMU_PD2_ENTRIES - 1));
	uint32_t pd1_idx = (uint32_t)((va >> NVGSP_GMMU_PD1_SHIFT) &
	    (NVGSP_GMMU_PD1_ENTRIES - 1));
	uint32_t pd0_idx = (uint32_t)((va >> NVGSP_GMMU_PD0_SHIFT) &
	    (NVGSP_GMMU_PD0_ENTRIES - 1));

	return (nvgsp_vmm_user_pt_find(vmm, pd2_idx, pd1_idx,
	    pd0_idx));
}

/*
 * nvgsp_vmm_clear_live_spt_range()
 *
 * Ownership:
 *   Borrows vmm and an already-owned user PT.  It rewrites only SPT leaves
 *   whose software state is currently valid or sparse; empty leaves are left
 *   untouched and reported to the caller by the returned count.
 *
 * Lifetime:
 *   The PT must remain linked in vmm while the helper updates software
 *   leaf-state and matching BAR1 PTE storage.  The caller owns the final
 *   flush/TLB invalidate boundary.
 *
 * Threading:
 *   Callers hold vmm->tok.  The helper performs no allocation, BO lookup,
 *   mapping-tree edit, or GPU fence wait.
 */
static uint32_t
nvgsp_vmm_clear_live_spt_range(struct nvgsp_vmm *vmm,
    struct nvgsp_vmm_user_pt *pt, uint32_t spt_idx, uint32_t count)
{
	struct nvgsp_state *sc = vmm->gsp;
	uint32_t cleared, cur, end;

	if (count == 0)
		return (0);
	cleared = 0;
	cur = spt_idx;
	end = spt_idx + count;
	while (cur < end) {
		uint32_t start, run;

		while (cur < end &&
		    !nvgsp_vmm_spt_mask_test(pt->valid_spt_mask, cur) &&
		    !nvgsp_vmm_spt_mask_test(pt->sparse_spt_mask, cur))
			cur++;
		start = cur;
		while (cur < end &&
		    (nvgsp_vmm_spt_mask_test(pt->valid_spt_mask, cur) ||
		    nvgsp_vmm_spt_mask_test(pt->sparse_spt_mask, cur)))
			cur++;
		run = cur - start;
		if (run == 0)
			continue;

		nvgsp_vmm_spt_mark_range_state(pt, start, run, 0, 0);
		nvgsp_bar_set_bar1_region64(sc,
		    pt->spt.bar1_gva + (uint64_t)start * 8, 0, run);
		vmm->stats.pte_fast_clear_count += run;
		vmm->stats.pte_fast_invalid_clear_count += run;
		nvgsp_vmm_note_bulk_clear(vmm, NVGSP_GMMU_SPT_SHIFT, run);
		vmm->stats.pte_leaf_clear_count[
		    nvgsp_vmm_page_shift_bucket(NVGSP_GMMU_SPT_SHIFT)] +=
		    run;
		cleared += run;
	}
	return (cleared);
}

/*
 * nvgsp_vmm_write_old_valid_pte_range()
 *
 * Ownership:
 *   Borrows vmm and an already-owned user PT.  It does not allocate or free
 *   page-table pages and does not change sparse-region ownership.
 *
 * Lifetime:
 *   The PT must remain linked in vmm for the duration of the call.  Callers
 *   hold vmm->tok while walking the range.
 *
 * Threading:
 *   Writes a contiguous run of leaf PTEs synchronously through BAR1.  The
 *   caller is responsible for the final VMM flush/TLB invalidate boundary.
 */
static void
nvgsp_vmm_write_old_valid_pte_range(struct nvgsp_vmm *vmm,
    struct nvgsp_vmm_user_pt *pt, uint32_t spt_idx, uint32_t count,
    uint64_t pte, enum nvgsp_vmm_clear_purpose purpose)
{
	struct nvgsp_state *sc = vmm->gsp;
	uint32_t cleared;

	if (count == 0)
		return;
	if (pte == 0) {
		nvgsp_vmm_clear_lpt_for_spt_range_purpose(vmm, pt, spt_idx,
		    count, purpose);
		cleared = nvgsp_vmm_clear_live_spt_range(vmm, pt, spt_idx,
		    count);
		nvgsp_vmm_note_clear_by_purpose(vmm, purpose,
		    NVGSP_GMMU_SPT_SHIFT, cleared);
		if (count > cleared)
			nvgsp_vmm_note_skip_clear(vmm, NVGSP_GMMU_SPT_SHIFT,
			    count - cleared);
		return;
	}

	nvgsp_vmm_clear_lpt_for_spt_range(vmm, pt, spt_idx, count);
	nvgsp_vmm_mark_spt_range_from_pte(pt, spt_idx, count, pte);
	nvgsp_bar_set_bar1_region64(sc, pt->spt.bar1_gva + spt_idx * 8,
	    pte, count);
	vmm->stats.pte_fast_clear_count += count;
	if (pte == nvgsp_pte_to_sparse())
		vmm->stats.pte_fast_sparse_clear_count += count;
	nvgsp_vmm_note_bulk_clear(vmm, NVGSP_GMMU_SPT_SHIFT, count);
	vmm->stats.pte_leaf_clear_count[
	    nvgsp_vmm_page_shift_bucket(NVGSP_GMMU_SPT_SHIFT)] += count;
}

/*
 * nvgsp_vmm_clear_spt_for_lpt_range()
 *
 * Ownership:
 *   Borrows vmm and an already-owned user PT.  The helper only updates the
 *   small-page PTE storage covered by the requested big-page range.
 *
 * Lifetime:
 *   The caller must ensure any live VM_BIND records covering the same range
 *   either match the new big-page mapping or have already been materialized
 *   into 4 KiB mappings before this clear is published.
 *
 * Threading:
 *   Callers hold vmm->tok and own the final flush/TLB invalidate boundary.
 */
static void
nvgsp_vmm_clear_spt_for_lpt_range(struct nvgsp_vmm *vmm,
    struct nvgsp_vmm_user_pt *pt, uint32_t lpt_idx, uint32_t count)
{
	uint32_t cleared, spt_count, spt_idx;

	if (count == 0)
		return;
	spt_idx = lpt_idx * NVGSP_GMMU_LPT_SPTE_COUNT;
	spt_count = count * NVGSP_GMMU_LPT_SPTE_COUNT;
	cleared = nvgsp_vmm_clear_live_spt_range(vmm, pt, spt_idx,
	    spt_count);
	nvgsp_vmm_note_conflict_clear(vmm, NVGSP_GMMU_SPT_SHIFT, cleared);
	if (spt_count > cleared)
		nvgsp_vmm_note_skip_clear(vmm, NVGSP_GMMU_SPT_SHIFT,
		    spt_count - cleared);
}

/*
 * nvgsp_vmm_clear_spt_for_lpt_invalid_range()
 *
 * Ownership:
 *   Borrows vmm and an already-owned user PT.  It clears only live SPT leaves
 *   covered by a final invalid LPT target; it does not consume mapping or
 *   sparse-region ownership.
 *
 * Lifetime:
 *   The PT remains linked for the caller's paired LPT invalid write.  The
 *   target range becomes semantically empty only after both SPT and LPT writes
 *   are visible and the caller performs the final invalidate.
 *
 * Threading:
 *   Callers hold vmm->tok.  The explicit purpose marks whether this clear is
 *   final invalid state or conflict resolution for a following target leaf.
 */
static void
nvgsp_vmm_clear_spt_for_lpt_invalid_range(struct nvgsp_vmm *vmm,
    struct nvgsp_vmm_user_pt *pt, uint32_t lpt_idx, uint32_t count,
    enum nvgsp_vmm_clear_purpose purpose)
{
	uint32_t cleared, spt_count, spt_idx;

	if (count == 0)
		return;
	spt_idx = lpt_idx * NVGSP_GMMU_LPT_SPTE_COUNT;
	spt_count = count * NVGSP_GMMU_LPT_SPTE_COUNT;
	cleared = nvgsp_vmm_clear_live_spt_range(vmm, pt, spt_idx,
	    spt_count);
	nvgsp_vmm_note_clear_by_purpose(vmm, purpose,
	    NVGSP_GMMU_SPT_SHIFT, cleared);
	if (spt_count > cleared)
		nvgsp_vmm_note_skip_clear(vmm, NVGSP_GMMU_SPT_SHIFT,
		    spt_count - cleared);
}

/*
 * nvgsp_vmm_write_new_valid_lpt_pte_linear()
 *
 * Ownership:
 *   Borrows vmm and an already-owned user PT.  It writes the big-page leaf PT
 *   only; caller-owned BO/binding state is not retained.
 *
 * Lifetime:
 *   The PT must remain linked until the write completes.  The mapping becomes
 *   visible to the GPU only after the caller's final VMM flush/TLB invalidate.
 *
 * Threading:
 *   Callers hold vmm->tok.  This is synchronous BAR1 MMIO and does not wait on
 *   GPU execution fences.
 */
static void
nvgsp_vmm_write_new_valid_lpt_pte_linear(struct nvgsp_vmm *vmm,
    struct nvgsp_vmm_user_pt *pt, uint32_t lpt_idx, uint64_t first_pte,
    uint64_t pte_step, uint32_t count)
{
	struct nvgsp_state *sc = vmm->gsp;

	if (count == 0)
		return;

	nvgsp_vmm_clear_spt_for_lpt_range(vmm, pt, lpt_idx, count);
	nvgsp_vmm_lpt_mark_range_state(pt, lpt_idx, count, 1, 0);
	nvgsp_bar_write_bar1_linear_region64(sc,
	    pt->lpt.bar1_gva + (uint64_t)lpt_idx * 8, first_pte, pte_step,
	    count);
	vmm->stats.pte_fast_write_count += count;
	vmm->stats.pte_leaf_write_count[
	    nvgsp_vmm_page_shift_bucket(NVGSP_GMMU_LPT_SHIFT)] += count;
}

static struct nvgsp_vmm_pd0 *
nvgsp_vmm_pd0_find_va(struct nvgsp_vmm *vmm, uint64_t va,
    uint32_t *pd0_idxp)
{
	uint32_t pd2_idx = (uint32_t)((va >> NVGSP_GMMU_PD2_SHIFT) &
	    (NVGSP_GMMU_PD2_ENTRIES - 1));
	uint32_t pd1_idx = (uint32_t)((va >> NVGSP_GMMU_PD1_SHIFT) &
	    (NVGSP_GMMU_PD1_ENTRIES - 1));
	uint32_t pd0_idx = (uint32_t)((va >> NVGSP_GMMU_PD0_SHIFT) &
	    (NVGSP_GMMU_PD0_ENTRIES - 1));

	if (pd0_idxp != NULL)
		*pd0_idxp = pd0_idx;
	return (nvgsp_vmm_pd0_find(vmm, pd2_idx, pd1_idx));
}

static int
nvgsp_vmm_pt_has_sparse_region(struct nvgsp_vmm *vmm,
    const struct nvgsp_vmm_user_pt *pt)
{
	struct nvgsp_vmm_sparse_region *region;
	uint64_t pt_start, pt_end;

	pt_start = ((uint64_t)pt->pd2_idx << NVGSP_GMMU_PD2_SHIFT) |
	    ((uint64_t)pt->pd1_idx << NVGSP_GMMU_PD1_SHIFT) |
	    ((uint64_t)pt->pd0_idx << NVGSP_GMMU_PD0_SHIFT);
	pt_end = pt_start + (1ULL << NVGSP_GMMU_PD0_SHIFT);

	LIST_FOREACH(region, &vmm->sparse_regions, link) {
		if (nvgsp_vmm_sparse_region_overlaps_range(region,
		    pt_start, pt_end - pt_start))
			return (1);
	}
	return (0);
}

/*
 * nvgsp_vmm_release_pd0_if_empty()
 *
 * Ownership:
 *   Borrows pd0 from vmm.  If every PD0 slot is empty, the helper consumes the
 *   pd0 object and releases its BAR1-backed page-table page.
 *
 * Lifetime:
 *   pd0 is invalid after this helper frees it.  Callers must not dereference
 *   pd0 after calling when nvgsp_vmm_pd0_has_live_slot() was false.
 *
 * Threading:
 *   Callers hold vmm->tok.  Parent PD1 writes are synchronous BAR1 MMIO; the
 *   enclosing commit owns the final flush/TLB invalidate.
 */
static void
nvgsp_vmm_release_pd0_if_empty(struct nvgsp_vmm *vmm,
    struct nvgsp_vmm_pd0 *pd0)
{
	struct nvgsp_state *sc = vmm->gsp;

	if (nvgsp_vmm_pd0_has_live_slot(pd0))
		return;

	nvgsp_bar_wr64_bar1(sc, pd0->pd1_page->bar1_gva + pd0->pd1_idx * 8,
	    0);
	LIST_REMOVE(pd0, lookup_link);
	LIST_REMOVE(pd0, link);
	nvgsp_bar_free_bar1_page(sc, &pd0->page);
	_kfree(pd0, M_NVGSP_VMM);
	vmm->stats.pd0_empty_free_count++;
}

/*
 * nvgsp_vmm_free_pt()
 *
 * Ownership:
 *   Consumes pt from vmm's live PT lists and releases its BAR1-backed LPT/SPT
 *   pages.  The caller must have already decided that the parent PDE may be
 *   cleared or replaced with empty_pde.
 *
 * Lifetime:
 *   pt is invalid after return.  Its parent pd0 may also be consumed if this
 *   was the last child PT and empty_pde is invalid.
 *
 * Threading:
 *   Callers hold vmm->tok.  This helper performs synchronous BAR1 writes but
 *   does not flush or invalidate; the enclosing VM_BIND commit owns that
 *   boundary.
 */
static void
nvgsp_vmm_free_pt(struct nvgsp_vmm *vmm,
    struct nvgsp_vmm_user_pt *pt, uint64_t empty_pde)
{
	struct nvgsp_state *sc = vmm->gsp;
	struct nvgsp_vmm_pd0 *pd0 = pt->pd0;

	if (empty_pde != 0)
		nvgsp_vmm_pd0_write_sparse_2m_slot(sc, pd0, pt->pd0_idx,
		    empty_pde);
	else
		nvgsp_vmm_pd0_write_empty_slot(sc, pd0, pt->pd0_idx);
	LIST_REMOVE(pt, lookup_link);
	LIST_REMOVE(pt, link);
	nvgsp_bar_free_bar1_page(sc, &pt->spt);
	nvgsp_bar_free_bar1_page(sc, &pt->lpt);
	_kfree(pt, M_NVGSP_VMM);
	vmm->stats.pt_empty_free_count++;

	nvgsp_vmm_release_pd0_if_empty(vmm, pd0);
}

/*
 * nvgsp_vmm_free_pt_preserve_pd0()
 *
 * Ownership:
 *   Consumes a child PT from vmm's live PT lists, but deliberately keeps the
 *   parent PD0 page owned by the VMM for a following prepared PD0 writer.
 *
 * Lifetime:
 *   pt is invalid after return.  The parent PD0 slot is empty and the PD0 page
 *   remains linked until the enclosing remap commit installs the next PD0
 *   state or a later reclaim sees it empty.
 *
 * Threading:
 *   Callers hold vmm->tok in a no-fail VM_BIND commit section.  This helper
 *   performs deterministic BAR1 writes and page-table frees only.
 */
static void
nvgsp_vmm_free_pt_preserve_pd0(struct nvgsp_vmm *vmm,
    struct nvgsp_vmm_user_pt *pt)
{
	struct nvgsp_state *sc = vmm->gsp;
	struct nvgsp_vmm_pd0 *pd0 = pt->pd0;

	nvgsp_vmm_pd0_write_empty_slot(sc, pd0, pt->pd0_idx);
	LIST_REMOVE(pt, lookup_link);
	LIST_REMOVE(pt, link);
	nvgsp_bar_free_bar1_page(sc, &pt->spt);
	nvgsp_bar_free_bar1_page(sc, &pt->lpt);
	_kfree(pt, M_NVGSP_VMM);
	vmm->stats.pt_empty_free_count++;
}

/*
 * nvgsp_vmm_free_pt_to_2m()
 *
 * Ownership:
 *   Consumes a child PT and replaces its parent PD0 slot with one 2 MiB valid
 *   leaf.  The caller owns the BO/mapping state that proves the replacement is
 *   semantically identical to the 64 KiB leaves being removed.
 *
 * Lifetime:
 *   pt is invalid after return.  The parent pd0 remains live because the same
 *   slot is now a 2 MiB leaf.
 *
 * Threading:
 *   Callers hold vmm->tok.  This helper performs deterministic BAR1 writes
 *   and page-table page frees; the caller owns the final invalidate.
 */
static void
nvgsp_vmm_free_pt_to_2m(struct nvgsp_vmm *vmm,
    struct nvgsp_vmm_user_pt *pt, uint64_t pte)
{
	struct nvgsp_state *sc = vmm->gsp;
	struct nvgsp_vmm_pd0 *pd0 = pt->pd0;

	nvgsp_vmm_pd0_write_valid_2m_slot(sc, pd0, pt->pd0_idx, pte);
	LIST_REMOVE(pt, lookup_link);
	LIST_REMOVE(pt, link);
	nvgsp_bar_free_bar1_page(sc, &pt->spt);
	nvgsp_bar_free_bar1_page(sc, &pt->lpt);
	_kfree(pt, M_NVGSP_VMM);
	vmm->stats.pt_empty_free_count++;
}

static void
nvgsp_vmm_reclaim_empty_pt(struct nvgsp_vmm *vmm,
    struct nvgsp_vmm_user_pt *pt, uint64_t empty_pde)
{
	if (pt->valid_pte_count != 0 || pt->valid_lpte_count != 0)
		return;
	if (pt->sparse_pte_count != 0 || pt->sparse_lpte_count != 0)
		return;
	if (nvgsp_vmm_pt_has_sparse_region(vmm, pt))
		return;

	nvgsp_vmm_free_pt(vmm, pt, empty_pde);
}

static uint64_t
nvgsp_vmm_pt_live_pages(const struct nvgsp_vmm_user_pt *pt)
{
	return ((uint64_t)pt->valid_pte_count + pt->sparse_pte_count +
	    ((uint64_t)pt->valid_lpte_count + pt->sparse_lpte_count) *
	    NVGSP_GMMU_LPT_SPTE_COUNT);
}

static void
nvgsp_vmm_note_pt_skip_clear(struct nvgsp_vmm *vmm,
    const struct nvgsp_vmm_user_pt *pt,
    enum nvgsp_vmm_clear_purpose purpose)
{
	uint64_t live_pages;

	live_pages = nvgsp_vmm_pt_live_pages(pt);
	vmm->stats.pt_skip_clear_count++;
	vmm->stats.pt_skip_clear_pages += NVGSP_GMMU_SPT_ENTRIES;
	if (purpose == NVGSP_VMM_CLEAR_CONFLICT) {
		vmm->stats.pt_conflict_clear_count++;
		vmm->stats.pt_conflict_clear_pages += live_pages;
	} else {
		vmm->stats.pt_final_clear_count++;
		vmm->stats.pt_final_clear_pages += live_pages;
	}
}

/*
 * nvgsp_vmm_skip_clear_full_pt()
 *
 * Ownership:
 *   Consumes pt only when the caller is unmapping the full 2 MiB PT window.
 *   No leaf PTE ownership remains after the parent PDE is cleared.
 *
 * Lifetime:
 *   pt is invalid on success.  On failure no state changes are made and the
 *   caller must fall back to ordinary leaf clear.
 *
 * Threading:
 *   Callers hold vmm->tok and have already proven the VM_BIND target covers
 *   the whole PT window.  This helper does not flush; the caller owns the
 *   final invalidate.
 */
static bool
nvgsp_vmm_skip_clear_full_pt(struct nvgsp_vmm *vmm,
    struct nvgsp_vmm_user_pt *pt,
    enum nvgsp_vmm_clear_purpose purpose)
{
	if (pt->sparse_pte_count != 0 || pt->sparse_lpte_count != 0)
		return (false);
	if (nvgsp_vmm_pt_has_sparse_region(vmm, pt))
		return (false);

	nvgsp_vmm_note_pt_skip_clear(vmm, pt, purpose);
	nvgsp_vmm_free_pt(vmm, pt, 0);
	return (true);
}

static void
nvgsp_vmm_unmap_existing_pte(struct nvgsp_vmm *vmm, uint64_t va,
    uint64_t pte, uint64_t empty_pde)
{
	struct nvgsp_state *sc = vmm->gsp;
	struct nvgsp_vmm_pd0 *pd0;
	struct nvgsp_vmm_user_pt *pt;
	uint32_t pd0_idx;

	pt = nvgsp_vmm_user_pt_find_va(vmm, va);
	if (pt == NULL) {
		if (empty_pde == 0) {
			pd0 = nvgsp_vmm_pd0_find_va(vmm, va, &pd0_idx);
			if (pd0 != NULL &&
			    (pd0->slot_state[pd0_idx] ==
			    NVGSP_VMM_PD0_SLOT_EMPTY ||
			    (va & ((1ULL << NVGSP_GMMU_PD0_SHIFT) - 1)) == 0)) {
				nvgsp_vmm_pd0_write_empty_slot(sc, pd0,
				    pd0_idx);
				nvgsp_vmm_release_pd0_if_empty(vmm, pd0);
			}
		}
		return;
	}
	(void)nvgsp_vmm_write_pt_pte(vmm, pt, va, pte);
	nvgsp_vmm_reclaim_empty_pt(vmm, pt, empty_pde);
}

static void
nvgsp_vmm_read_pte(struct nvgsp_vmm *vmm, uint64_t va,
    struct nvgsp_vmm_pte_info *info)
{
	struct nvgsp_state *sc = vmm->gsp;
	struct nvgsp_vmm_user_pt *pt;
	uint32_t pd2_idx, pd1_idx, pd0_idx, lpt_idx, spt_idx;

	pd2_idx = (uint32_t)((va >> NVGSP_GMMU_PD2_SHIFT) &
	    (NVGSP_GMMU_PD2_ENTRIES - 1));
	pd1_idx = (uint32_t)((va >> NVGSP_GMMU_PD1_SHIFT) &
	    (NVGSP_GMMU_PD1_ENTRIES - 1));
	pd0_idx = (uint32_t)((va >> NVGSP_GMMU_PD0_SHIFT) &
	    (NVGSP_GMMU_PD0_ENTRIES - 1));
	lpt_idx = nvgsp_vmm_lpt_idx(va);
	spt_idx = nvgsp_vmm_spt_idx(va);

	bzero(info, sizeof(*info));
	info->va = va;
	info->pd2_idx = pd2_idx;
	info->pd1_idx = pd1_idx;
	info->pd0_idx = pd0_idx;
	info->lpt_idx = lpt_idx;
	info->spt_idx = spt_idx;

	lwkt_gettoken(&vmm->tok);
	pt = nvgsp_vmm_user_pt_find(vmm, pd2_idx, pd1_idx, pd0_idx);
	if (pt == NULL) {
		lwkt_reltoken(&vmm->tok);
		return;
	}

	info->has_pt = 1;
	info->lpte = (uint64_t)nvgsp_bar_rd32_bar1(sc,
	    pt->lpt.bar1_gva + lpt_idx * 8);
	info->lpte |= (uint64_t)nvgsp_bar_rd32_bar1(sc,
	    pt->lpt.bar1_gva + lpt_idx * 8 + 4) << 32;
	info->pte = (uint64_t)nvgsp_bar_rd32_bar1(sc,
	    pt->spt.bar1_gva + spt_idx * 8);
	info->pte |= (uint64_t)nvgsp_bar_rd32_bar1(sc,
	    pt->spt.bar1_gva + spt_idx * 8 + 4) << 32;
	lwkt_reltoken(&vmm->tok);
}

static void
nvgsp_vmm_debug_dump_pte(struct nvgsp_vmm *vmm, uint64_t va)
{
	struct nvgsp_vmm_pte_info info;

	nvgsp_vmm_read_pte(vmm, va, &info);
	if (!info.has_pt) {
		nvgpu_log(NVGPU_LOG_DEBUG,
		    "gsp_vmm: pte va=0x%016jx pd2=%u pd1=%u pd0=%u lpt=%u spt=%u missing-pt sparse=0x%016jx\n",
		    (uintmax_t)info.va, info.pd2_idx, info.pd1_idx,
		    info.pd0_idx, info.lpt_idx, info.spt_idx,
		    (uintmax_t)vmm->sparse_page.paddr);
		return;
	}
	nvgpu_log(NVGPU_LOG_DEBUG,
	    "gsp_vmm: pte va=0x%016jx pd2=%u pd1=%u pd0=%u lpt=%u lpte=0x%016jx spt=%u pte=0x%016jx sparse=0x%016jx sparse_pte=0x%016jx\n",
	    (uintmax_t)info.va, info.pd2_idx, info.pd1_idx, info.pd0_idx,
	    info.lpt_idx, (uintmax_t)info.lpte, info.spt_idx,
	    (uintmax_t)info.pte,
	    (uintmax_t)vmm->sparse_page.paddr,
	    (uintmax_t)nvgsp_pte_to_sparse());
}

static uint64_t
nvgsp_vmm_dirty_set_page_count(const struct nvgsp_vmm_dirty_set *dirty)
{
	uint64_t pages = 0;

	if (dirty == NULL)
		return (0);
	if (dirty->page_count != 0)
		return (dirty->page_count);
	for (uint32_t i = 0; i < dirty->range_count; i++) {
		const struct nvgsp_vmm_dirty_range *range =
		    &dirty->ranges[i];

		if (range->end <= range->start)
			continue;
		pages += (range->end - range->start) / NVGSP_GMMU_PT_PAGE_SIZE;
	}
	return (pages);
}

/*
 * nvgsp_vmm_flush_common()
 *
 * Ownership:
 *   Borrows vmm and an optional dirty set.  The backend consumes only scalar
 *   range facts and never retains dirty-set storage or remap ownership.
 *
 * Lifetime:
 *   PTE/PDE writes issued before this call become visible to GMMU after the
 *   BAR1 flush and hardware invalidate complete.  Dirty range storage only has
 *   to live through this call.
 *
 * Threading:
 *   Takes vmm->tok while flushing backend writes and issuing the TU102
 *   invalidate.  The caller owns higher-level VM_BIND/job ordering and must not
 *   publish fences or release retired BO refs before this call returns.
 */
static void
nvgsp_vmm_flush_common(struct nvgsp_vmm *vmm,
    const struct nvgsp_vmm_dirty_set *dirty)
{
	struct nvgsp_state *sc = vmm->gsp;
	uint64_t profile_start = nvgsp_vmm_profile_now_us(sc);
	uint32_t dirty_ranges = dirty != NULL ? dirty->range_count : 0;

	lwkt_gettoken(&vmm->tok);
	nvgsp_bar_flush_bar1(sc);
	vmm->stats.pte_backend_flush_count++;
	if (dirty_ranges != 0) {
		vmm->stats.dirty_flush_count++;
		vmm->stats.dirty_flush_range_count += dirty_ranges;
		vmm->stats.dirty_flush_pages +=
		    nvgsp_vmm_dirty_set_page_count(dirty);
		if (dirty->overflow)
			vmm->stats.dirty_flush_overflow_count++;
		/*
		 * TU102/GSP exposes the same PAGE_ALL invalidate shape as
		 * Linux nouveau tu102_vmm_flush().  The dirty set is still the
		 * backend boundary; this counter marks the current whole-PDB
		 * fallback until a narrower hardware/RM command is proven.
		 */
		vmm->stats.dirty_flush_all_fallback_count++;
	}
	nvgsp_vmm_invalidate(vmm);
	vmm->stats.flush_count++;
	nvgsp_vmm_profile_add_us(sc, &vmm->stats.flush_us, profile_start);
	lwkt_reltoken(&vmm->tok);
}

void
nvgsp_vmm_flush(struct nvgsp_vmm *vmm)
{
	nvgsp_vmm_flush_common(vmm, NULL);
}

/*
 * nvgsp_vmm_flush_dirty()
 *
 * Ownership:
 *   Borrows a VMM and a caller-owned dirty set.  It does not retain dirty
 *   ranges after the call and does not own any VM_BIND plan objects.
 *
 * Lifetime:
 *   Completes the visibility boundary for all PTE/PDE writes described by the
 *   dirty set before returning.  Callers may signal fences or release retired
 *   BO refs only after this function returns.
 *
 * Threading:
 *   May be called while the caller holds the outer remap serialization.  The
 *   helper takes vmm->tok internally for backend write visibility and hardware
 *   invalidate, matching nvgsp_vmm_flush().
 */
void
nvgsp_vmm_flush_dirty(struct nvgsp_vmm *vmm,
    const struct nvgsp_vmm_dirty_set *dirty)
{
	nvgsp_vmm_flush_common(vmm, dirty);
}

int
nvgsp_vmm_map_sysmem_noflush(struct nvgsp_vmm *vmm, uint64_t va,
    vm_paddr_t paddr, uint64_t size)
{
	uint64_t off;
	int err;

	if ((va | paddr | size) & (NVGSP_GMMU_PT_PAGE_SIZE - 1))
		return (EINVAL);

	lwkt_gettoken(&vmm->tok);
	for (off = 0; off < size; off += NVGSP_GMMU_PT_PAGE_SIZE) {
		err = nvgsp_vmm_write_pte(vmm, va + off,
		    nvgsp_pte_to_sysmem((uint64_t)paddr + off));
		if (err != 0) {
			lwkt_reltoken(&vmm->tok);
			return (err);
		}
	}
	lwkt_reltoken(&vmm->tok);
	return (0);
}

int
nvgsp_vmm_map_sysmem(struct nvgsp_vmm *vmm, uint64_t va,
    vm_paddr_t paddr, uint64_t size)
{
	int err = nvgsp_vmm_map_sysmem_noflush(vmm, va, paddr, size);

	if (err == 0)
		nvgsp_vmm_flush(vmm);
	return (err);
}

int
nvgsp_vmm_map_sysmem_kva_noflush(struct nvgsp_vmm *vmm, uint64_t va,
    void *kva, uint64_t size, uint8_t kind)
{
	uint64_t kind_bits = (uint64_t)kind << NVGSP_PTE_KIND_SHIFT;
	uint64_t off;
	int err;

	if (((uintptr_t)kva | va | size) & (NVGSP_GMMU_PT_PAGE_SIZE - 1))
		return (EINVAL);

	lwkt_gettoken(&vmm->tok);
	for (off = 0; off < size; off += NVGSP_GMMU_PT_PAGE_SIZE) {
		vm_paddr_t paddr = vtophys((uint8_t *)kva + off);

		err = nvgsp_vmm_write_pte(vmm, va + off,
		    nvgsp_pte_to_sysmem((uint64_t)paddr) | kind_bits);
		if (err != 0) {
			lwkt_reltoken(&vmm->tok);
			return (err);
		}
	}
	lwkt_reltoken(&vmm->tok);
	return (0);
}

/*
 * nvgsp_vmm_map_sysmem_bo_worker()
 *
 * Ownership:
 *   Borrows vmm and bo.  It does not take GEM/BO references and does not own
 *   the VM binding; callers must keep the BO populated and pinned.
 *
 * Lifetime:
 *   In prepared_only mode the target PTs must already be linked in vmm by
 *   nvgsp_vmm_ensure_pt_range().  The written PTEs become visible only
 *   after the caller performs the enclosing VMM flush/TLB invalidate.
 *
 * Threading:
 *   Acquires vmm->tok while writing PTEs.  prepared_only never allocates page
 *   tables; the legacy mode may allocate through user_pt_get() for internal
 *   non-VM_BIND callers.
 */
static int
nvgsp_vmm_map_sysmem_bo_worker(struct nvgsp_vmm *vmm, uint64_t va,
    const struct nvgpu_bo *bo, uint64_t bo_offset, uint64_t size, uint8_t kind,
    int prepared_only)
{
	uint64_t kind_bits = (uint64_t)kind << NVGSP_PTE_KIND_SHIFT;
	uint64_t off;
	int err;

	if ((va | bo_offset | size) & (NVGSP_GMMU_PT_PAGE_SIZE - 1))
		return (EINVAL);

	lwkt_gettoken(&vmm->tok);
	for (off = 0; off < size;) {
		struct nvgsp_vmm_user_pt *pt;
		uint64_t cur = va + off;
		uint32_t spt_idx, count, i;

		if (prepared_only) {
			pt = nvgsp_vmm_user_pt_find_va(vmm, cur);
			if (pt == NULL) {
				lwkt_reltoken(&vmm->tok);
				return (ENOENT);
			}
		} else {
			err = nvgsp_vmm_user_pt_get(vmm, cur, &pt);
			if (err != 0) {
				lwkt_reltoken(&vmm->tok);
				return (err);
			}
		}
		spt_idx = (uint32_t)((cur >> NVGSP_GMMU_SPT_SHIFT) &
		    (NVGSP_GMMU_SPT_ENTRIES - 1));
		count = nvgsp_vmm_spt_chunk_count(cur, size - off);
		nvgsp_vmm_clear_lpt_for_spt_range(vmm, pt, spt_idx,
		    count);
		for (i = 0; i < count; i++) {
			uint64_t page_off = off + (uint64_t)i * NVGSP_GMMU_PT_PAGE_SIZE;
			vm_paddr_t paddr;

			err = nvgpu_bo_get_paddr_at(bo, bo_offset + page_off, &paddr);
			if (err != 0) {
				lwkt_reltoken(&vmm->tok);
				return (err);
			}
				nvgsp_vmm_write_new_valid_pt_pte_raw(vmm, pt,
				    spt_idx + i, nvgsp_pte_to_sysmem((uint64_t)paddr) |
				    kind_bits);
			}
			nvgsp_vmm_note_bulk_write(vmm,
			    NVGSP_GMMU_SPT_SHIFT, count);
			off += (uint64_t)count * NVGSP_GMMU_PT_PAGE_SIZE;
		}
	lwkt_reltoken(&vmm->tok);
	return (0);
}

static int
nvgsp_vmm_map_sysmem_bo_noflush(struct nvgsp_vmm *vmm, uint64_t va,
    const struct nvgpu_bo *bo, uint64_t bo_offset, uint64_t size, uint8_t kind)
{
	return (nvgsp_vmm_map_sysmem_bo_worker(vmm, va, bo, bo_offset,
	    size, kind, 0));
}

int
nvgsp_vmm_map_sysmem_bo_prepared_noflush(struct nvgsp_vmm *vmm,
    uint64_t va, const struct nvgpu_bo *bo, uint64_t bo_offset, uint64_t size,
    uint8_t kind)
{
	return (nvgsp_vmm_map_sysmem_bo_worker(vmm, va, bo, bo_offset,
	    size, kind, 1));
}

static int
nvgsp_vmm_check_sysmem_paddr_snapshot(const vm_paddr_t *paddrs,
    uint32_t page_count, uint8_t page_shift)
{
	uint64_t page_size;
	uint64_t first;

	if (paddrs == NULL || page_count == 0)
		return (EINVAL);
	if (page_shift != NVGSP_GMMU_SPT_SHIFT &&
	    page_shift != NVGSP_GMMU_LPT_SHIFT &&
	    page_shift != NVGSP_GMMU_PD0_SHIFT)
		return (EINVAL);

	page_size = 1ULL << page_shift;
	first = (uint64_t)paddrs[0];
	if ((first & (page_size - 1)) != 0)
		return (EINVAL);
	if (page_count > 1 &&
	    first > UINT64_MAX -
	    (uint64_t)(page_count - 1) * NVGSP_GMMU_PT_PAGE_SIZE)
		return (EINVAL);
	for (uint32_t i = 0; i < page_count; i++) {
		uint64_t expected = first +
		    (uint64_t)i * NVGSP_GMMU_PT_PAGE_SIZE;

		if ((uint64_t)paddrs[i] != expected)
			return (EINVAL);
	}
	return (0);
}

/*
 * nvgsp_vmm_map_sysmem_paddrs_page_prepared_noflush()
 *
 * Ownership:
 *   Borrows vmm and a caller-owned physical-page snapshot.  It does not retain
 *   the array and does not own the backing BO; VM_BIND prepare keeps that
 *   backing pinned for the enclosing operation.
 *
 * Lifetime:
 *   paddrs must contain one 4 KiB page address for every page in the target VA
 *   range and remain valid until this function returns.  The written PTEs are
 *   published only after the caller performs the enclosing VMM flush/invalidate.
 *
 * Threading:
 *   Acquires vmm->tok while updating leaf-state and BAR1 PTEs.  This is a
 *   prepared-only writer: it direct-lookups existing PTs and never allocates
 *   page tables or queries BO backing.
 */
int
nvgsp_vmm_map_sysmem_paddrs_page_prepared_noflush(
    struct nvgsp_vmm *vmm, uint64_t va, const vm_paddr_t *paddrs,
    uint32_t page_count, uint8_t kind, uint8_t page_shift)
{
	uint64_t kind_bits = (uint64_t)kind << NVGSP_PTE_KIND_SHIFT;
	uint64_t off;
	uint32_t page_index;
	int err;

	if (paddrs == NULL || page_count == 0 ||
	    (va & (NVGSP_GMMU_PT_PAGE_SIZE - 1)) != 0)
		return (EINVAL);
	if (page_shift == NVGSP_GMMU_LPT_SHIFT ||
	    page_shift == NVGSP_GMMU_PD0_SHIFT) {
		uint64_t page_size = 1ULL << page_shift;
		uint32_t pages_per_leaf =
		    (uint32_t)(page_size / NVGSP_GMMU_PT_PAGE_SIZE);

		if ((va & (page_size - 1)) != 0 ||
		    (page_count % pages_per_leaf) != 0)
			return (EINVAL);
		err = nvgsp_vmm_check_sysmem_paddr_snapshot(paddrs,
		    page_count, page_shift);
		if (err != 0)
			return (err);
	} else if (page_shift != NVGSP_GMMU_SPT_SHIFT) {
		return (EINVAL);
	}

	lwkt_gettoken(&vmm->tok);
	if (page_count > UINT64_MAX / NVGSP_GMMU_PT_PAGE_SIZE) {
		lwkt_reltoken(&vmm->tok);
		return (EINVAL);
	}
	err = nvgsp_vmm_check_prepared_pt_range_locked(vmm, va,
	    (uint64_t)page_count * NVGSP_GMMU_PT_PAGE_SIZE,
	    page_shift);
	if (err != 0) {
		lwkt_reltoken(&vmm->tok);
		return (err);
	}
	if (page_shift == NVGSP_GMMU_PD0_SHIFT) {
		uint32_t pages_per_leaf =
		    (uint32_t)(NVGSP_GMMU_PD0_PAGE_SIZE /
		    NVGSP_GMMU_PT_PAGE_SIZE);
		uint32_t pd0_count = 0;

		for (page_index = 0, off = 0; page_index < page_count;
		    page_index += pages_per_leaf,
		    off += NVGSP_GMMU_PD0_PAGE_SIZE) {
			struct nvgsp_vmm_pd0 *pd0;
			uint64_t cur = va + off;
			uint64_t pte = nvgsp_pte_to_sysmem(
			    (uint64_t)paddrs[page_index]) | kind_bits;
			uint32_t pd0_idx;

			pd0 = nvgsp_vmm_pd0_find_va(vmm, cur, &pd0_idx);
			if (pd0 == NULL) {
				lwkt_reltoken(&vmm->tok);
				return (EIO);
			}
			if (pd0->slot_state[pd0_idx] ==
			    NVGSP_VMM_PD0_SLOT_CHILD) {
				lwkt_reltoken(&vmm->tok);
				return (EBUSY);
			}
			nvgsp_vmm_pd0_write_valid_2m_slot(vmm->gsp, pd0,
			    pd0_idx, pte);
			pd0_count++;
		}
		vmm->stats.pte_fast_write_count += pd0_count;
		vmm->stats.pte_leaf_write_count[
		    nvgsp_vmm_page_shift_bucket(NVGSP_GMMU_PD0_SHIFT)] +=
		    pd0_count;
		nvgsp_vmm_note_bulk_write(vmm, NVGSP_GMMU_PD0_SHIFT,
		    pd0_count);
		lwkt_reltoken(&vmm->tok);
		return (0);
	}
	if (page_shift == NVGSP_GMMU_LPT_SHIFT) {
		uint64_t pte_step = NVGSP_GMMU_LPT_PAGE_SIZE >>
		    NVGSP_PT_ADDR_SHIFT;

		for (page_index = 0, off = 0; page_index < page_count;) {
			struct nvgsp_vmm_user_pt *pt;
			uint64_t cur = va + off;
			uint64_t first_pte;
			uint32_t lpt_idx, count;

			pt = nvgsp_vmm_user_pt_find_va(vmm, cur);
			if (pt == NULL) {
				lwkt_reltoken(&vmm->tok);
				return (ENOENT);
			}

			lpt_idx = nvgsp_vmm_lpt_idx(cur);
			count = nvgsp_vmm_lpt_chunk_count(cur,
			    (uint64_t)(page_count - page_index) *
			    NVGSP_GMMU_PT_PAGE_SIZE);
			first_pte = nvgsp_pte_to_sysmem(
			    (uint64_t)paddrs[page_index]) | kind_bits;
			nvgsp_vmm_write_new_valid_lpt_pte_linear(vmm, pt,
			    lpt_idx, first_pte, pte_step, count);
			nvgsp_vmm_note_bulk_write(vmm,
			    NVGSP_GMMU_LPT_SHIFT, count);
			page_index += count * NVGSP_GMMU_LPT_SPTE_COUNT;
			off += (uint64_t)count * NVGSP_GMMU_LPT_PAGE_SIZE;
		}
		lwkt_reltoken(&vmm->tok);
		return (0);
	}

	for (page_index = 0, off = 0; page_index < page_count;) {
		struct nvgsp_vmm_user_pt *pt;
		uint64_t cur = va + off;
		uint32_t spt_idx, count;

		pt = nvgsp_vmm_user_pt_find_va(vmm, cur);
		if (pt == NULL) {
			lwkt_reltoken(&vmm->tok);
			return (ENOENT);
		}

		spt_idx = (uint32_t)((cur >> NVGSP_GMMU_SPT_SHIFT) &
		    (NVGSP_GMMU_SPT_ENTRIES - 1));
		count = nvgsp_vmm_spt_chunk_count(cur,
		    (uint64_t)(page_count - page_index) *
		    NVGSP_GMMU_PT_PAGE_SIZE);
		nvgsp_vmm_write_new_valid_pt_pte_paddrs(vmm, pt,
		    spt_idx, paddrs + page_index, count, kind_bits);
		nvgsp_vmm_note_bulk_write(vmm, NVGSP_GMMU_SPT_SHIFT,
		    count);
		page_index += count;
		off += (uint64_t)count * NVGSP_GMMU_PT_PAGE_SIZE;
	}
	lwkt_reltoken(&vmm->tok);
	return (0);
}

static int
nvgsp_vmm_map_sysmem_paddrs_prepared_noflush(struct nvgsp_vmm *vmm,
    uint64_t va, const vm_paddr_t *paddrs, uint32_t page_count, uint8_t kind)
{
	return (nvgsp_vmm_map_sysmem_paddrs_page_prepared_noflush(vmm, va,
	    paddrs, page_count, kind, NVGSP_GMMU_SPT_SHIFT));
}

static int
nvgsp_vmm_map_sysmem_kva(struct nvgsp_vmm *vmm, uint64_t va,
    void *kva, uint64_t size, uint8_t kind)
{
	int err = nvgsp_vmm_map_sysmem_kva_noflush(vmm, va, kva, size, kind);

	if (err == 0)
		nvgsp_vmm_flush(vmm);
	return (err);
}

static int
nvgsp_vmm_map_vram_flags_spt_worker(struct nvgsp_vmm *vmm,
    uint64_t va, uint64_t paddr, uint64_t size, uint8_t priv, uint8_t ro,
    uint8_t kind, int prepared_only)
{
	uint64_t kind_bits = (uint64_t)kind << NVGSP_PTE_KIND_SHIFT;
	uint64_t flags = NVGSP_PTE_APERTURE_VRAM | NVGSP_PTE_VALID | kind_bits;
	uint64_t pte_step = NVGSP_GMMU_PT_PAGE_SIZE >> NVGSP_PT_ADDR_SHIFT;
	uint64_t off;
	int err;

	if ((va | paddr | size) & (NVGSP_GMMU_PT_PAGE_SIZE - 1))
		return (EINVAL);
	if (priv)
		flags |= NVGSP_PTE_PRIV;
	if (ro)
		flags |= NVGSP_PTE_RO;

	lwkt_gettoken(&vmm->tok);
	if (prepared_only) {
		err = nvgsp_vmm_check_prepared_pt_range_locked(vmm, va,
		    size, NVGSP_GMMU_SPT_SHIFT);
		if (err != 0) {
			lwkt_reltoken(&vmm->tok);
			return (err);
		}
	}
	for (off = 0; off < size;) {
		struct nvgsp_vmm_user_pt *pt;
		uint64_t cur = va + off;
		uint64_t first_pte;
		uint32_t spt_idx, count;

		if (prepared_only) {
			pt = nvgsp_vmm_user_pt_find_va(vmm, cur);
			if (pt == NULL) {
				lwkt_reltoken(&vmm->tok);
				return (ENOENT);
			}
		} else {
			err = nvgsp_vmm_user_pt_get(vmm, cur, &pt);
			if (err != 0) {
				lwkt_reltoken(&vmm->tok);
				return (err);
			}
		}
			spt_idx = (uint32_t)((cur >> NVGSP_GMMU_SPT_SHIFT) &
			    (NVGSP_GMMU_SPT_ENTRIES - 1));
			count = nvgsp_vmm_spt_chunk_count(cur, size - off);
			first_pte = ((paddr + off) >> NVGSP_PT_ADDR_SHIFT) | flags;
			nvgsp_vmm_write_new_valid_pt_pte_linear(vmm, pt, spt_idx,
			    first_pte, pte_step, count);
			nvgsp_vmm_note_bulk_write(vmm,
			    NVGSP_GMMU_SPT_SHIFT, count);
		off += (uint64_t)count * NVGSP_GMMU_PT_PAGE_SIZE;
	}
	lwkt_reltoken(&vmm->tok);
	return (0);
}

static int
nvgsp_vmm_map_vram_flags_lpt_worker(struct nvgsp_vmm *vmm,
    uint64_t va, uint64_t paddr, uint64_t size, uint8_t priv, uint8_t ro,
    uint8_t kind, int prepared_only)
{
	uint64_t kind_bits = (uint64_t)kind << NVGSP_PTE_KIND_SHIFT;
	uint64_t flags = NVGSP_PTE_APERTURE_VRAM | NVGSP_PTE_VALID | kind_bits;
	uint64_t pte_step = NVGSP_GMMU_LPT_PAGE_SIZE >> NVGSP_PT_ADDR_SHIFT;
	uint64_t off;
	int err;

	if ((va | paddr | size) & (NVGSP_GMMU_LPT_PAGE_SIZE - 1))
		return (EINVAL);
	if (priv)
		flags |= NVGSP_PTE_PRIV;
	if (ro)
		flags |= NVGSP_PTE_RO;

	lwkt_gettoken(&vmm->tok);
	if (prepared_only) {
		err = nvgsp_vmm_check_prepared_pt_range_locked(vmm, va,
		    size, NVGSP_GMMU_LPT_SHIFT);
		if (err != 0) {
			lwkt_reltoken(&vmm->tok);
			return (err);
		}
	}
	for (off = 0; off < size;) {
		struct nvgsp_vmm_user_pt *pt;
		uint64_t cur = va + off;
		uint64_t first_pte;
		uint32_t lpt_idx, count;

		if (prepared_only) {
			pt = nvgsp_vmm_user_pt_find_va(vmm, cur);
			if (pt == NULL) {
				lwkt_reltoken(&vmm->tok);
				return (ENOENT);
			}
		} else {
			err = nvgsp_vmm_user_pt_get(vmm, cur, &pt);
			if (err != 0) {
				lwkt_reltoken(&vmm->tok);
				return (err);
			}
		}
			lpt_idx = nvgsp_vmm_lpt_idx(cur);
			count = nvgsp_vmm_lpt_chunk_count(cur, size - off);
			first_pte = ((paddr + off) >> NVGSP_PT_ADDR_SHIFT) | flags;
			nvgsp_vmm_write_new_valid_lpt_pte_linear(vmm, pt, lpt_idx,
			    first_pte, pte_step, count);
			nvgsp_vmm_note_bulk_write(vmm,
			    NVGSP_GMMU_LPT_SHIFT, count);
		off += (uint64_t)count * NVGSP_GMMU_LPT_PAGE_SIZE;
	}
	lwkt_reltoken(&vmm->tok);
	return (0);
}

/*
 * nvgsp_vmm_map_vram_flags_*_worker()
 *
 * Ownership:
 *   Borrows vmm and caller-provided physical VRAM metadata.  It does not take
 *   BO/GEM references; VM_BIND callers keep the live binding pinned.
 *
 * Lifetime:
 *   prepared_only requires the LPT/SPT storage to exist before entry.  The
 *   caller owns the final VMM flush/TLB invalidate that publishes the PTEs.
 *
 * Threading:
 *   Writers hold vmm->tok while updating leaf-state and BAR1 PTEs.  The
 *   prepared path never allocates PTs; the legacy path may allocate for
 *   internal RM/GSP users that still rely on the older helper contract.
 */
static int
nvgsp_vmm_map_vram_flags_spt_noflush(struct nvgsp_vmm *vmm,
    uint64_t va, uint64_t paddr, uint64_t size, uint8_t priv, uint8_t ro,
    uint8_t kind)
{
	return (nvgsp_vmm_map_vram_flags_spt_worker(vmm, va, paddr,
	    size, priv, ro, kind, 0));
}

static int
nvgsp_vmm_map_vram_flags_lpt_noflush(struct nvgsp_vmm *vmm,
    uint64_t va, uint64_t paddr, uint64_t size, uint8_t priv, uint8_t ro,
    uint8_t kind)
{
	return (nvgsp_vmm_map_vram_flags_lpt_worker(vmm, va, paddr,
	    size, priv, ro, kind, 0));
}

static int
nvgsp_vmm_map_vram_flags_spt_prepared_noflush(struct nvgsp_vmm *vmm,
    uint64_t va, uint64_t paddr, uint64_t size, uint8_t priv, uint8_t ro,
    uint8_t kind)
{
	return (nvgsp_vmm_map_vram_flags_spt_worker(vmm, va, paddr,
	    size, priv, ro, kind, 1));
}

static int
nvgsp_vmm_map_vram_flags_lpt_prepared_noflush(struct nvgsp_vmm *vmm,
    uint64_t va, uint64_t paddr, uint64_t size, uint8_t priv, uint8_t ro,
    uint8_t kind)
{
	return (nvgsp_vmm_map_vram_flags_lpt_worker(vmm, va, paddr,
	    size, priv, ro, kind, 1));
}

/*
 * nvgsp_vmm_map_vram_flags_pd0_noflush()
 *
 * Ownership:
 *   Borrows vmm and caller-owned VRAM physical range metadata.  It does not
 *   acquire BO, GEM, or VM binding ownership.
 *
 * Lifetime:
 *   The target PD0 slots must not contain lower LPT/SPT child tables.  Existing
 *   same-size valid or sparse PD0 leaves are overwritten directly.  The caller
 *   owns any required remap materialization before calling and must publish the
 *   final VMM flush after this helper returns.
 *
 * Threading:
 *   Acquires vmm->tok internally.  The first pass allocates all needed PD0
 *   pages and verifies empty target slots; the second pass is deterministic
 *   BAR1 MMIO and cannot allocate.
 */
static int
nvgsp_vmm_map_vram_flags_pd0_noflush(struct nvgsp_vmm *vmm,
    uint64_t va, uint64_t paddr, uint64_t size, uint8_t priv, uint8_t ro,
    uint8_t kind)
{
	uint64_t kind_bits = (uint64_t)kind << NVGSP_PTE_KIND_SHIFT;
	uint64_t flags = NVGSP_PTE_APERTURE_VRAM | NVGSP_PTE_VALID | kind_bits;
	uint64_t page_size = 1ULL << NVGSP_GMMU_PD0_SHIFT;
	uint64_t off;
	uint32_t count = 0;
	int err;

	if (size == 0)
		return (0);
	if ((va | paddr | size) & (page_size - 1))
		return (EINVAL);
	if (priv)
		flags |= NVGSP_PTE_PRIV;
	if (ro)
		flags |= NVGSP_PTE_RO;

	lwkt_gettoken(&vmm->tok);
	for (off = 0; off < size; off += page_size) {
		struct nvgsp_vmm_pd0 *pd0;
		uint64_t cur = va + off;
		uint32_t pd2_idx, pd1_idx, pd0_idx;

		pd2_idx = (uint32_t)((cur >> NVGSP_GMMU_PD2_SHIFT) &
		    (NVGSP_GMMU_PD2_ENTRIES - 1));
		pd1_idx = (uint32_t)((cur >> NVGSP_GMMU_PD1_SHIFT) &
		    (NVGSP_GMMU_PD1_ENTRIES - 1));
		pd0_idx = (uint32_t)((cur >> NVGSP_GMMU_PD0_SHIFT) &
		    (NVGSP_GMMU_PD0_ENTRIES - 1));
		err = nvgsp_vmm_pd0_get(vmm, pd2_idx, pd1_idx, &pd0);
		if (err != 0) {
			lwkt_reltoken(&vmm->tok);
			return (err);
		}
		if (pd0->slot_state[pd0_idx] == NVGSP_VMM_PD0_SLOT_CHILD) {
			lwkt_reltoken(&vmm->tok);
			return (EBUSY);
		}
	}

	for (off = 0; off < size; off += page_size) {
		struct nvgsp_vmm_pd0 *pd0;
		uint64_t cur = va + off;
		uint64_t pte = ((paddr + off) >> NVGSP_PT_ADDR_SHIFT) | flags;
		uint32_t pd0_idx;

		pd0 = nvgsp_vmm_pd0_find_va(vmm, cur, &pd0_idx);
		if (pd0 == NULL) {
			lwkt_reltoken(&vmm->tok);
			return (EIO);
		}
		nvgsp_vmm_pd0_write_valid_2m_slot(vmm->gsp, pd0,
		    pd0_idx, pte);
		count++;
	}
	vmm->stats.pte_fast_write_count += count;
	vmm->stats.pte_leaf_write_count[
	    nvgsp_vmm_page_shift_bucket(NVGSP_GMMU_PD0_SHIFT)] += count;
	nvgsp_vmm_note_bulk_write(vmm, NVGSP_GMMU_PD0_SHIFT, count);
	lwkt_reltoken(&vmm->tok);
	return (0);
}

/*
 * nvgsp_vmm_map_vram_flags_pd0_prepared_noflush()
 *
 * Ownership:
 *   Borrows vmm and caller-owned VRAM physical range metadata.  It does not
 *   acquire BO, GEM, VM binding, or page-table ownership.
 *
 * Lifetime:
 *   The parent PD0 pages and non-child target slots must already have been
 *   prepared and kept stable by VM_BIND serialization.  Existing same-size PD0
 *   leaves are overwritten directly, and the new 2 MiB leaves become visible
 *   only after the caller performs the enclosing VMM flush/TLB invalidate.
 *
 * Threading:
 *   Acquires vmm->tok while validating prepared PD0 slots and writing BAR1
 *   PD0 leaf entries.  It never allocates PD0 pages, creates child LPT/SPT
 *   tables, queries user objects, or changes state outside the requested
 *   range.
 */
static int
nvgsp_vmm_map_vram_flags_pd0_prepared_noflush(struct nvgsp_vmm *vmm,
    uint64_t va, uint64_t paddr, uint64_t size, uint8_t priv, uint8_t ro,
    uint8_t kind)
{
	uint64_t kind_bits = (uint64_t)kind << NVGSP_PTE_KIND_SHIFT;
	uint64_t flags = NVGSP_PTE_APERTURE_VRAM | NVGSP_PTE_VALID | kind_bits;
	uint64_t off;
	uint32_t count = 0;
	int err;

	if (size == 0)
		return (0);
	if ((va | paddr | size) & (NVGSP_GMMU_PD0_PAGE_SIZE - 1))
		return (EINVAL);
	if (priv)
		flags |= NVGSP_PTE_PRIV;
	if (ro)
		flags |= NVGSP_PTE_RO;

	lwkt_gettoken(&vmm->tok);
	err = nvgsp_vmm_check_prepared_pt_range_locked(vmm, va, size,
	    NVGSP_GMMU_PD0_SHIFT);
	if (err != 0) {
		lwkt_reltoken(&vmm->tok);
		return (err);
	}

	for (off = 0; off < size; off += NVGSP_GMMU_PD0_PAGE_SIZE) {
		struct nvgsp_vmm_pd0 *pd0;
		uint64_t cur = va + off;
		uint64_t pte = ((paddr + off) >> NVGSP_PT_ADDR_SHIFT) | flags;
		uint32_t pd0_idx;

		pd0 = nvgsp_vmm_pd0_find_va(vmm, cur, &pd0_idx);
		if (pd0 == NULL) {
			lwkt_reltoken(&vmm->tok);
			return (EIO);
		}
		if (pd0->slot_state[pd0_idx] == NVGSP_VMM_PD0_SLOT_CHILD) {
			lwkt_reltoken(&vmm->tok);
			return (EBUSY);
		}
		nvgsp_vmm_pd0_write_valid_2m_slot(vmm->gsp, pd0,
		    pd0_idx, pte);
		count++;
	}
	vmm->stats.pte_fast_write_count += count;
	vmm->stats.pte_leaf_write_count[
	    nvgsp_vmm_page_shift_bucket(NVGSP_GMMU_PD0_SHIFT)] += count;
	nvgsp_vmm_note_bulk_write(vmm, NVGSP_GMMU_PD0_SHIFT, count);
	lwkt_reltoken(&vmm->tok);
	return (0);
}

/*
 * nvgsp_vmm_promote_vram_64k_noflush()
 *
 * Ownership:
 *   Borrows vmm and caller-owned VRAM physical range metadata.  It does not
 *   acquire BO, GEM, or VM binding ownership, and it does not allocate or free
 *   page-table pages.
 *
 * Lifetime:
 *   The covered SPT pages must already exist and describe the same VA range
 *   in the caller's live mapping tracker.  This helper rewrites the hardware
 *   representation from 4 KiB SPT leaves to 64 KiB LPT leaves; the caller must
 *   update the live mapping page_shift before publishing the final VMM flush.
 *
 * Threading:
 *   Acquires vmm->tok internally.  The first pass verifies every covered PT is
 *   already present and that each target LPT slot is backed by complete valid
 *   SPT leaves with no sparse/LPT conflict, so the second pass is
 *   deterministic and cannot allocate.  The caller owns the surrounding
 *   VM_BIND serialization and final flush/TLB-invalidate boundary.
 */
int
nvgsp_vmm_promote_vram_64k_noflush(struct nvgsp_vmm *vmm,
    uint64_t va, uint64_t paddr, uint64_t size, uint8_t priv, uint8_t ro,
    uint8_t kind)
{
	uint64_t kind_bits = (uint64_t)kind << NVGSP_PTE_KIND_SHIFT;
	uint64_t flags = NVGSP_PTE_APERTURE_VRAM | NVGSP_PTE_VALID | kind_bits;
	uint64_t pte_step = NVGSP_GMMU_LPT_PAGE_SIZE >> NVGSP_PT_ADDR_SHIFT;
	uint64_t off;
	int err;

	if (size == 0)
		return (0);
	if ((va | paddr | size) & (NVGSP_GMMU_LPT_PAGE_SIZE - 1))
		return (EINVAL);
	if (priv)
		flags |= NVGSP_PTE_PRIV;
	if (ro)
		flags |= NVGSP_PTE_RO;

	lwkt_gettoken(&vmm->tok);
	for (off = 0; off < size;) {
		struct nvgsp_vmm_user_pt *pt;
		uint64_t cur = va + off;
		uint32_t count;

		pt = nvgsp_vmm_user_pt_find_va(vmm, cur);
		if (pt == NULL) {
			lwkt_reltoken(&vmm->tok);
			return (ENOENT);
		}
		count = nvgsp_vmm_lpt_chunk_count(cur, size - off);
		err = nvgsp_vmm_pt_check_promote_64k(pt,
		    nvgsp_vmm_lpt_idx(cur), count);
		if (err != 0) {
			lwkt_reltoken(&vmm->tok);
			return (err);
		}
		off += (uint64_t)count * NVGSP_GMMU_LPT_PAGE_SIZE;
	}

	for (off = 0; off < size;) {
		struct nvgsp_vmm_user_pt *pt;
		uint64_t cur = va + off;
		uint64_t first_pte;
		uint32_t lpt_idx, count;

		pt = nvgsp_vmm_user_pt_find_va(vmm, cur);
		if (pt == NULL) {
			lwkt_reltoken(&vmm->tok);
			return (EIO);
		}
		lpt_idx = nvgsp_vmm_lpt_idx(cur);
		count = nvgsp_vmm_lpt_chunk_count(cur, size - off);
		first_pte = ((paddr + off) >> NVGSP_PT_ADDR_SHIFT) | flags;
		nvgsp_vmm_write_new_valid_lpt_pte_linear(vmm, pt,
		    lpt_idx, first_pte, pte_step, count);
		nvgsp_vmm_note_bulk_write(vmm, NVGSP_GMMU_LPT_SHIFT,
		    count);
		off += (uint64_t)count * NVGSP_GMMU_LPT_PAGE_SIZE;
	}
	lwkt_reltoken(&vmm->tok);
	return (0);
}

/*
 * nvgsp_vmm_promote_vram_2m_noflush()
 *
 * Ownership:
 *   Borrows vmm and caller-owned VRAM physical range metadata.  It does not
 *   acquire BO, GEM, or live mapping ownership.
 *
 * Lifetime:
 *   Each covered 2 MiB window must already be represented by a complete set
 *   of 64 KiB LPT leaves with identical mapping semantics in the caller's live
 *   mapping tree.  This helper only rewrites the GMMU representation; the
 *   caller must update live mapping page_shift before publishing the final
 *   VMM flush.
 *
 * Threading:
 *   Acquires vmm->tok internally.  The first pass verifies the whole range,
 *   and the second pass performs deterministic BAR1 writes and child-table
 *   frees.  No allocation or user object lookup occurs after verification.
 */
int
nvgsp_vmm_promote_vram_2m_noflush(struct nvgsp_vmm *vmm,
    uint64_t va, uint64_t paddr, uint64_t size, uint8_t priv, uint8_t ro,
    uint8_t kind)
{
	uint64_t kind_bits = (uint64_t)kind << NVGSP_PTE_KIND_SHIFT;
	uint64_t flags = NVGSP_PTE_APERTURE_VRAM | NVGSP_PTE_VALID | kind_bits;
	uint64_t page_size = 1ULL << NVGSP_GMMU_PD0_SHIFT;
	uint64_t off;
	uint32_t count = 0;

	if (size == 0)
		return (0);
	if ((va | paddr | size) & (page_size - 1))
		return (EINVAL);
	if (priv)
		flags |= NVGSP_PTE_PRIV;
	if (ro)
		flags |= NVGSP_PTE_RO;

	lwkt_gettoken(&vmm->tok);
	for (off = 0; off < size; off += page_size) {
		struct nvgsp_vmm_user_pt *pt;

		pt = nvgsp_vmm_user_pt_find_va(vmm, va + off);
		if (pt == NULL) {
			lwkt_reltoken(&vmm->tok);
			return (ENOENT);
		}
		if (pt->valid_lpte_count != NVGSP_GMMU_LPT_ENTRIES ||
		    pt->valid_lpt_mask != UINT32_MAX ||
		    pt->sparse_lpt_mask != 0 ||
		    pt->sparse_lpte_count != 0 ||
		    pt->valid_pte_count != 0 ||
		    pt->sparse_pte_count != 0 ||
		    nvgsp_vmm_pt_has_sparse_region(vmm, pt)) {
			lwkt_reltoken(&vmm->tok);
			return (EBUSY);
		}
	}

	for (off = 0; off < size; off += page_size) {
		struct nvgsp_vmm_user_pt *pt;
		uint64_t pte = ((paddr + off) >> NVGSP_PT_ADDR_SHIFT) | flags;

		pt = nvgsp_vmm_user_pt_find_va(vmm, va + off);
		if (pt == NULL) {
			lwkt_reltoken(&vmm->tok);
			return (EIO);
		}
		nvgsp_vmm_free_pt_to_2m(vmm, pt, pte);
		count++;
	}
	vmm->stats.pte_leaf_clear_count[
	    nvgsp_vmm_page_shift_bucket(NVGSP_GMMU_LPT_SHIFT)] +=
	    (uint64_t)count * NVGSP_GMMU_LPT_ENTRIES;
	vmm->stats.pte_fast_write_count += count;
	vmm->stats.pte_leaf_write_count[
	    nvgsp_vmm_page_shift_bucket(NVGSP_GMMU_PD0_SHIFT)] += count;
	nvgsp_vmm_note_bulk_clear(vmm, NVGSP_GMMU_LPT_SHIFT,
	    (uint64_t)count * NVGSP_GMMU_LPT_ENTRIES);
	nvgsp_vmm_note_bulk_write(vmm, NVGSP_GMMU_PD0_SHIFT, count);
	lwkt_reltoken(&vmm->tok);
	return (0);
}

/*
 * nvgsp_vmm_promote_sysmem_2m_noflush()
 *
 * Ownership:
 *   Borrows vmm and a caller-owned sysmem/GART paddr snapshot.  It does not
 *   retain the paddr array, acquire BO/GEM ownership, or allocate page tables.
 *
 * Lifetime:
 *   Each covered 2 MiB window must already be represented by a complete child
 *   PT whose 64 KiB LPT leaves match the caller's live mapping semantics.
 *   The caller must keep the paddr snapshot stable until this helper returns
 *   and update the live mapping tree before publishing the final flush.
 *
 * Threading:
 *   Acquires vmm->tok internally.  The first pass validates the entire range
 *   and paddr snapshot; the second pass performs deterministic BAR1 writes and
 *   child-table frees.  No allocation, BO lookup, or backing query occurs
 *   after validation starts.
 */
int
nvgsp_vmm_promote_sysmem_2m_noflush(struct nvgsp_vmm *vmm,
    uint64_t va, const vm_paddr_t *paddrs, uint32_t page_count, uint8_t kind)
{
	uint64_t kind_bits = (uint64_t)kind << NVGSP_PTE_KIND_SHIFT;
	uint64_t page_size = 1ULL << NVGSP_GMMU_PD0_SHIFT;
	uint64_t size;
	uint32_t pages_per_leaf =
	    (uint32_t)(NVGSP_GMMU_PD0_PAGE_SIZE / NVGSP_GMMU_PT_PAGE_SIZE);
	uint32_t page_index;
	uint32_t count = 0;
	int err;

	if (paddrs == NULL || page_count == 0 ||
	    page_count > UINT64_MAX / NVGSP_GMMU_PT_PAGE_SIZE ||
	    (page_count % pages_per_leaf) != 0)
		return (EINVAL);
	size = (uint64_t)page_count * NVGSP_GMMU_PT_PAGE_SIZE;
	if ((va | size) & (page_size - 1))
		return (EINVAL);
	err = nvgsp_vmm_check_sysmem_paddr_snapshot(paddrs, page_count,
	    NVGSP_GMMU_PD0_SHIFT);
	if (err != 0)
		return (err);

	lwkt_gettoken(&vmm->tok);
	for (page_index = 0; page_index < page_count;
	    page_index += pages_per_leaf) {
		struct nvgsp_vmm_user_pt *pt;
		uint64_t cur = va +
		    (uint64_t)page_index * NVGSP_GMMU_PT_PAGE_SIZE;

		pt = nvgsp_vmm_user_pt_find_va(vmm, cur);
		if (pt == NULL) {
			lwkt_reltoken(&vmm->tok);
			return (ENOENT);
		}
		if (pt->valid_lpte_count != NVGSP_GMMU_LPT_ENTRIES ||
		    pt->valid_lpt_mask != UINT32_MAX ||
		    pt->sparse_lpt_mask != 0 ||
		    pt->sparse_lpte_count != 0 ||
		    pt->valid_pte_count != 0 ||
		    pt->sparse_pte_count != 0 ||
		    nvgsp_vmm_pt_has_sparse_region(vmm, pt)) {
			lwkt_reltoken(&vmm->tok);
			return (EBUSY);
		}
	}

	for (page_index = 0; page_index < page_count;
	    page_index += pages_per_leaf) {
		struct nvgsp_vmm_user_pt *pt;
		uint64_t cur = va +
		    (uint64_t)page_index * NVGSP_GMMU_PT_PAGE_SIZE;
		uint64_t pte = nvgsp_pte_to_sysmem(
		    (uint64_t)paddrs[page_index]) | kind_bits;

		pt = nvgsp_vmm_user_pt_find_va(vmm, cur);
		if (pt == NULL) {
			lwkt_reltoken(&vmm->tok);
			return (EIO);
		}
		nvgsp_vmm_free_pt_to_2m(vmm, pt, pte);
		count++;
	}
	vmm->stats.pte_leaf_clear_count[
	    nvgsp_vmm_page_shift_bucket(NVGSP_GMMU_LPT_SHIFT)] +=
	    (uint64_t)count * NVGSP_GMMU_LPT_ENTRIES;
	vmm->stats.pte_fast_write_count += count;
	vmm->stats.pte_leaf_write_count[
	    nvgsp_vmm_page_shift_bucket(NVGSP_GMMU_PD0_SHIFT)] += count;
	nvgsp_vmm_note_bulk_clear(vmm, NVGSP_GMMU_LPT_SHIFT,
	    (uint64_t)count * NVGSP_GMMU_LPT_ENTRIES);
	nvgsp_vmm_note_bulk_write(vmm, NVGSP_GMMU_PD0_SHIFT, count);
	lwkt_reltoken(&vmm->tok);
	return (0);
}

/*
 * nvgsp_vmm_prepare_split_vram_2m()
 *
 * Ownership:
 *   Allocates an unlinked child LPT/SPT pair for one valid 2 MiB PD0 leaf and
 *   transfers that prepared page-table ownership to *ppt.  If the PD0 slot is
 *   already a child table, *ppt is NULL and the caller owns nothing.
 *
 * Lifetime:
 *   The prepared PT is private until commit_split_vram_2m_noflush() links it
 *   into vmm.  A failed or abandoned prepare must be released with
 *   abort_split_vram_2m().  The old 2 MiB PD0 leaf remains untouched.  The new
 *   child LPT/SPT pages stay empty: split only prepares child-table ownership,
 *   while keep ranges and final target ranges are written by their own remap
 *   writers in the commit section.
 *
 * Threading:
 *   May sleep and may allocate BAR1-backed page-table pages, so callers must
 *   run this in VM_BIND prepare before the no-fail commit section.  It borrows
 *   vmm->tok only long enough to validate current PD0 ownership.
 */
int
nvgsp_vmm_prepare_split_vram_2m(struct nvgsp_vmm *vmm, uint64_t va,
    struct nvgsp_vmm_user_pt **ppt)
{
	struct nvgsp_state *sc = vmm->gsp;
	struct nvgsp_vmm_user_pt *existing;
	struct nvgsp_vmm_user_pt *pt;
	struct nvgsp_vmm_pd0 *pd0;
	uint32_t pd2_idx, pd1_idx, pd0_idx;
	int err;

	*ppt = NULL;
	if (va & ((1ULL << NVGSP_GMMU_PD0_SHIFT) - 1))
		return (EINVAL);

	pd2_idx = (uint32_t)((va >> NVGSP_GMMU_PD2_SHIFT) &
	    (NVGSP_GMMU_PD2_ENTRIES - 1));
	pd1_idx = (uint32_t)((va >> NVGSP_GMMU_PD1_SHIFT) &
	    (NVGSP_GMMU_PD1_ENTRIES - 1));
	pd0_idx = (uint32_t)((va >> NVGSP_GMMU_PD0_SHIFT) &
	    (NVGSP_GMMU_PD0_ENTRIES - 1));

	lwkt_gettoken(&vmm->tok);
	existing = nvgsp_vmm_user_pt_find(vmm, pd2_idx, pd1_idx,
	    pd0_idx);
	if (existing != NULL) {
		lwkt_reltoken(&vmm->tok);
		return (0);
	}
	pd0 = nvgsp_vmm_pd0_find(vmm, pd2_idx, pd1_idx);
	if (pd0 == NULL ||
	    pd0->slot_state[pd0_idx] != NVGSP_VMM_PD0_SLOT_VALID_2M) {
		lwkt_reltoken(&vmm->tok);
		return (ENOENT);
	}
	lwkt_reltoken(&vmm->tok);

	pt = kmalloc(sizeof(*pt), M_NVGSP_VMM, M_WAITOK | M_ZERO);
	pt->pd0 = pd0;
	pt->pd2_idx = pd2_idx;
	pt->pd1_idx = pd1_idx;
	pt->pd0_idx = pd0_idx;

	err = nvgsp_bar_alloc_bar1_page_kind(sc, &pt->lpt,
	    NVGSP_VRAM_VMM_PT, pt);
	if (err != 0)
		goto fail;
	err = nvgsp_bar_alloc_bar1_page_kind(sc, &pt->spt,
	    NVGSP_VRAM_VMM_PT, pt);
	if (err != 0)
		goto fail;

	nvgsp_vmm_zero_bar1_page(sc, &pt->lpt);
	nvgsp_vmm_zero_bar1_page(sc, &pt->spt);
	*ppt = pt;
	return (0);

fail:
	nvgsp_vmm_abort_split_vram_2m(vmm, pt);
	return (err);
}

/*
 * nvgsp_vmm_check_split_vram_2m()
 *
 * Ownership:
 *   Borrows vmm and the prepared split PT.  It does not consume pt, link it
 *   into the VMM tree, write PD0, allocate page tables, or free ownership.
 *
 * Lifetime:
 *   The result is valid while VM remap serialization keeps the PD0 slot and
 *   any existing child table stable.  A NULL pt means prepare observed an
 *   already-linked child table, and this helper verifies the same condition
 *   still holds.
 *
 * Threading:
 *   Acquires vmm->tok for a read-only state check.  This is the preflight half
 *   of commit_split_vram_2m_noflush(); callers use it to validate every split
 *   in a larger materialize plan before the first PD0 slot is rewritten.
 */
int
nvgsp_vmm_check_split_vram_2m(struct nvgsp_vmm *vmm, uint64_t va,
    struct nvgsp_vmm_user_pt *pt)
{
	struct nvgsp_vmm_user_pt *existing;
	struct nvgsp_vmm_pd0 *pd0;
	uint32_t pd2_idx, pd1_idx, pd0_idx;
	int err = 0;

	if (va & ((1ULL << NVGSP_GMMU_PD0_SHIFT) - 1))
		return (EINVAL);

	pd2_idx = (uint32_t)((va >> NVGSP_GMMU_PD2_SHIFT) &
	    (NVGSP_GMMU_PD2_ENTRIES - 1));
	pd1_idx = (uint32_t)((va >> NVGSP_GMMU_PD1_SHIFT) &
	    (NVGSP_GMMU_PD1_ENTRIES - 1));
	pd0_idx = (uint32_t)((va >> NVGSP_GMMU_PD0_SHIFT) &
	    (NVGSP_GMMU_PD0_ENTRIES - 1));

	lwkt_gettoken(&vmm->tok);
	existing = nvgsp_vmm_user_pt_find(vmm, pd2_idx, pd1_idx,
	    pd0_idx);
	if (existing != NULL) {
		err = (pt == NULL ? 0 : EEXIST);
		goto out;
	}
	if (pt == NULL || pt->pd2_idx != pd2_idx || pt->pd1_idx != pd1_idx ||
	    pt->pd0_idx != pd0_idx) {
		err = EINVAL;
		goto out;
	}
	pd0 = nvgsp_vmm_pd0_find(vmm, pd2_idx, pd1_idx);
	if (pd0 == NULL || pd0 != pt->pd0 ||
	    pd0->slot_state[pd0_idx] != NVGSP_VMM_PD0_SLOT_VALID_2M)
		err = EIO;
out:
	lwkt_reltoken(&vmm->tok);
	return (err);
}

/*
 * nvgsp_vmm_commit_split_vram_2m_noflush()
 *
 * Ownership:
 *   Consumes pt on success and links it into vmm as the child LPT/SPT pair for
 *   va's PD0 slot.  If pt is NULL, the slot must already be a child table and
 *   no ownership is consumed.
 *
 * Lifetime:
 *   On success, lower-page writers may use the child table immediately.  The
 *   caller owns the final GMMU invalidate; this helper only flushes BAR1 so
 *   the freshly zeroed child tables and rewritten PD0 slot are visible before
 *   later lower-leaf writes.
 *
 * Threading:
 *   Runs in the VM_BIND no-fail commit section and only acquires vmm->tok.  It
 *   does not allocate, pin, lookup GEM handles, or sleep on user-owned state.
 */
int
nvgsp_vmm_commit_split_vram_2m_noflush(struct nvgsp_vmm *vmm,
    uint64_t va, struct nvgsp_vmm_user_pt *pt)
{
	struct nvgsp_state *sc = vmm->gsp;
	struct nvgsp_vmm_user_pt *existing;
	struct nvgsp_vmm_pd0 *pd0;
	uint32_t pd2_idx, pd1_idx, pd0_idx;

	if (va & ((1ULL << NVGSP_GMMU_PD0_SHIFT) - 1))
		return (EINVAL);

	pd2_idx = (uint32_t)((va >> NVGSP_GMMU_PD2_SHIFT) &
	    (NVGSP_GMMU_PD2_ENTRIES - 1));
	pd1_idx = (uint32_t)((va >> NVGSP_GMMU_PD1_SHIFT) &
	    (NVGSP_GMMU_PD1_ENTRIES - 1));
	pd0_idx = (uint32_t)((va >> NVGSP_GMMU_PD0_SHIFT) &
	    (NVGSP_GMMU_PD0_ENTRIES - 1));

	lwkt_gettoken(&vmm->tok);
	existing = nvgsp_vmm_user_pt_find(vmm, pd2_idx, pd1_idx,
	    pd0_idx);
	if (existing != NULL) {
		lwkt_reltoken(&vmm->tok);
		return (pt == NULL ? 0 : EEXIST);
	}
	if (pt == NULL || pt->pd2_idx != pd2_idx || pt->pd1_idx != pd1_idx ||
	    pt->pd0_idx != pd0_idx) {
		lwkt_reltoken(&vmm->tok);
		return (EINVAL);
	}
	pd0 = nvgsp_vmm_pd0_find(vmm, pd2_idx, pd1_idx);
	if (pd0 == NULL || pd0 != pt->pd0 ||
	    pd0->slot_state[pd0_idx] != NVGSP_VMM_PD0_SLOT_VALID_2M) {
		lwkt_reltoken(&vmm->tok);
		return (EIO);
	}

	nvgsp_vmm_pd0_write_child_slot(sc, pd0, pd0_idx,
	    nvgsp_pde_to_vram(pt->lpt.vram_paddr),
	    nvgsp_pde_to_vram(pt->spt.vram_paddr));
	nvgsp_bar_flush_bar1(sc);
	LIST_INSERT_HEAD(&vmm->user_pt_pages, pt, link);
	nvgsp_vmm_user_pt_lookup_insert(vmm, pt);
	lwkt_reltoken(&vmm->tok);
	return (0);
}

/*
 * nvgsp_vmm_abort_split_vram_2m()
 *
 * Ownership:
 *   Consumes an unlinked PT returned by prepare_split_vram_2m().  Passing NULL
 *   is allowed and consumes nothing.
 *
 * Lifetime:
 *   Only call this for PTs that were not successfully committed.  Linked PTs
 *   are owned by vmm and must be reclaimed by the normal page-table teardown.
 *
 * Threading:
 *   Does not acquire vmm->tok because the PT is not visible in vmm lists or
 *   lookup tables.  It only frees private BAR1-backed pages.
 */
void
nvgsp_vmm_abort_split_vram_2m(struct nvgsp_vmm *vmm,
    struct nvgsp_vmm_user_pt *pt)
{
	struct nvgsp_state *sc = vmm->gsp;

	if (pt == NULL)
		return;
	if (pt->spt.vram_paddr != 0)
		nvgsp_bar_free_bar1_page(sc, &pt->spt);
	if (pt->lpt.vram_paddr != 0)
		nvgsp_bar_free_bar1_page(sc, &pt->lpt);
	_kfree(pt, M_NVGSP_VMM);
}

static int
nvgsp_vmm_map_vram_flags_page_noflush(struct nvgsp_vmm *vmm,
    uint64_t va, uint64_t paddr, uint64_t size, uint8_t priv, uint8_t ro,
    uint8_t kind, uint8_t page_shift)
{
	if (page_shift == NVGSP_GMMU_PD0_SHIFT)
		return (nvgsp_vmm_map_vram_flags_pd0_noflush(vmm, va,
		    paddr, size, priv, ro, kind));
	if (page_shift == NVGSP_GMMU_LPT_SHIFT)
		return (nvgsp_vmm_map_vram_flags_lpt_noflush(vmm, va,
		    paddr, size, priv, ro, kind));
	if (page_shift != NVGSP_GMMU_SPT_SHIFT)
		return (EINVAL);
	return (nvgsp_vmm_map_vram_flags_spt_noflush(vmm, va, paddr,
	    size, priv, ro, kind));
}

int
nvgsp_vmm_map_vram_flags_page_prepared_noflush(struct nvgsp_vmm *vmm,
    uint64_t va, uint64_t paddr, uint64_t size, uint8_t priv, uint8_t ro,
    uint8_t kind, uint8_t page_shift)
{
	if (page_shift == NVGSP_GMMU_PD0_SHIFT)
		return (nvgsp_vmm_map_vram_flags_pd0_prepared_noflush(vmm,
		    va, paddr, size, priv, ro, kind));
	if (page_shift == NVGSP_GMMU_LPT_SHIFT)
		return (nvgsp_vmm_map_vram_flags_lpt_prepared_noflush(vmm,
		    va, paddr, size, priv, ro, kind));
	if (page_shift != NVGSP_GMMU_SPT_SHIFT)
		return (EINVAL);
	return (nvgsp_vmm_map_vram_flags_spt_prepared_noflush(vmm, va,
	    paddr, size, priv, ro, kind));
}

int
nvgsp_vmm_map_vram_flags_noflush(struct nvgsp_vmm *vmm, uint64_t va,
    uint64_t paddr, uint64_t size, uint8_t priv, uint8_t ro, uint8_t kind)
{
	return (nvgsp_vmm_map_vram_flags_page_noflush(vmm, va, paddr,
	    size, priv, ro, kind, NVGSP_GMMU_SPT_SHIFT));
}

static int
nvgsp_vmm_map_vram_flags(struct nvgsp_vmm *vmm, uint64_t va,
    uint64_t paddr, uint64_t size, uint8_t priv, uint8_t ro, uint8_t kind)
{
	int err = nvgsp_vmm_map_vram_flags_noflush(vmm, va, paddr, size,
	    priv, ro, kind);

	if (err == 0)
		nvgsp_vmm_flush(vmm);
	return (err);
}

int
nvgsp_vmm_map_vram(struct nvgsp_vmm *vmm, uint64_t va,
	uint64_t paddr, uint64_t size, uint8_t kind)
{
	return (nvgsp_vmm_map_vram_flags(vmm, va, paddr, size, 0, 0, kind));
}

static int
nvgsp_vmm_unmap_noflush(struct nvgsp_vmm *vmm, uint64_t va, uint64_t size)
{
	uint64_t off;

	if ((va | size) & (NVGSP_GMMU_PT_PAGE_SIZE - 1))
		return (EINVAL);

	lwkt_gettoken(&vmm->tok);
	for (off = 0; off < size; off += NVGSP_GMMU_PT_PAGE_SIZE) {
		uint64_t pte = nvgsp_vmm_range_has_sparse_region(vmm,
		    va + off, NVGSP_GMMU_PT_PAGE_SIZE) ?
		    nvgsp_pte_to_sparse() : 0;

		nvgsp_vmm_unmap_existing_pte(vmm, va + off, pte, 0);
	}
	lwkt_reltoken(&vmm->tok);
	return (0);
}

/*
 * nvgsp_vmm_check_unmap_valid_range_locked()
 *
 * Ownership:
 *   Borrows vmm and the caller-owned VA range.  It does not write PTEs,
 *   allocate page-table storage, release PTs, or mutate sparse-region state.
 *
 * Lifetime:
 *   The result is valid while the caller keeps VM remap serialization and
 *   vmm->tok held.  It proves that a following valid-clear writer will not
 *   discover an unhandled parent/child ownership conflict after clearing
 *   earlier chunks.
 *
 * Threading:
 *   Callers hold vmm->tok.  preserve_target_pts is used by remap-to-sparse.
 *   For SPT/LPT targets, a live 2 MiB parent must already be materialized so
 *   the child storage survives for the sparse writer.  For a PD0 sparse
 *   target, a full child PT may be consumed only when no linked sparse region
 *   still depends on it; the parent PD0 storage is preserved for the following
 *   prepared PD0 sparse writer.
 */
static int
nvgsp_vmm_check_unmap_valid_range_locked(struct nvgsp_vmm *vmm,
    uint64_t va, uint64_t size, int preserve_target_pts,
    uint8_t preserve_page_shift)
{
	uint64_t off;

	if ((va | size) & (NVGSP_GMMU_PT_PAGE_SIZE - 1))
		return (EINVAL);

	for (off = 0; off < size;) {
		struct nvgsp_vmm_pd0 *pd0;
		struct nvgsp_vmm_user_pt *pt;
		uint64_t cur = va + off;
		uint64_t remaining_pages;
		uint32_t pd0_idx, spt_idx, count;

		pt = nvgsp_vmm_user_pt_find_va(vmm, cur);
		spt_idx = (uint32_t)((cur >> NVGSP_GMMU_SPT_SHIFT) &
		    (NVGSP_GMMU_SPT_ENTRIES - 1));
		remaining_pages = (size - off) / NVGSP_GMMU_PT_PAGE_SIZE;
		count = (uint32_t)MIN(remaining_pages,
		    NVGSP_GMMU_SPT_ENTRIES - spt_idx);
		if (pt != NULL) {
			if (preserve_target_pts &&
			    preserve_page_shift == NVGSP_GMMU_PD0_SHIFT) {
				if (spt_idx != 0 ||
				    count != NVGSP_GMMU_SPT_ENTRIES)
					return (EBUSY);
				if (nvgsp_vmm_pt_has_sparse_region(vmm, pt))
					return (EBUSY);
			}
			off += (uint64_t)count * NVGSP_GMMU_PT_PAGE_SIZE;
			continue;
		}

		pd0 = nvgsp_vmm_pd0_find_va(vmm, cur, &pd0_idx);
		if (pd0 != NULL && pd0->slot_state[pd0_idx] !=
		    NVGSP_VMM_PD0_SLOT_EMPTY) {
			if (preserve_target_pts &&
			    preserve_page_shift != NVGSP_GMMU_PD0_SHIFT)
				return (EBUSY);
			if (spt_idx != 0 || count != NVGSP_GMMU_SPT_ENTRIES)
				return (EBUSY);
		}
		off += (uint64_t)count * NVGSP_GMMU_PT_PAGE_SIZE;
	}
	return (0);
}

/*
 * nvgsp_vmm_write_invalid_spt_prepared_locked()
 *
 * Ownership:
 *   Borrows vmm and the caller-owned VA range.  It consumes no BO mapping or
 *   sparse-region ownership; callers must unlink mapping/region state as part
 *   of the enclosing remap plan.
 *
 * Lifetime:
 *   The target range is rewritten with the hardware invalid encoding at 4 KiB
 *   granularity.  The explicit purpose decides whether that write is semantic
 *   final invalid state or only conflict resolution for a following target
 *   writer.  If preserve_target_pts is false, empty child PTs may be reclaimed
 *   before the caller's final flush/invalidate; otherwise target PTs remain
 *   linked for a following prepared writer.
 *
 * Threading:
 *   Callers hold vmm->tok and are in a prepared commit section.  This helper
 *   does not allocate page tables, pin BOs, lookup handles, or wait on fences.
 */
static int
nvgsp_vmm_write_invalid_spt_prepared_locked(struct nvgsp_vmm *vmm,
    uint64_t va, uint64_t size, int preserve_target_pts,
    enum nvgsp_vmm_clear_purpose purpose)
{
	uint64_t off;
	int err;

	if ((va | size) & (NVGSP_GMMU_PT_PAGE_SIZE - 1))
		return (EINVAL);

	err = nvgsp_vmm_check_unmap_valid_range_locked(vmm, va, size,
	    preserve_target_pts, NVGSP_GMMU_SPT_SHIFT);
	if (err != 0)
		return (err);

	for (off = 0; off < size;) {
		struct nvgsp_vmm_pd0 *pd0;
		struct nvgsp_vmm_user_pt *pt;
		uint64_t cur = va + off;
		uint64_t remaining_pages;
		uint32_t pd0_idx, spt_idx, count;

		pt = nvgsp_vmm_user_pt_find_va(vmm, cur);
		spt_idx = (uint32_t)((cur >> NVGSP_GMMU_SPT_SHIFT) &
		    (NVGSP_GMMU_SPT_ENTRIES - 1));
		remaining_pages = (size - off) / NVGSP_GMMU_PT_PAGE_SIZE;
		count = (uint32_t)MIN(remaining_pages,
		    NVGSP_GMMU_SPT_ENTRIES - spt_idx);
		if (pt != NULL) {
			if (preserve_target_pts || spt_idx != 0 ||
			    count != NVGSP_GMMU_SPT_ENTRIES ||
			    !nvgsp_vmm_skip_clear_full_pt(vmm, pt,
			    purpose)) {
				nvgsp_vmm_write_old_valid_pte_range(vmm,
				    pt, spt_idx, count, 0, purpose);
				if (!preserve_target_pts)
					nvgsp_vmm_reclaim_empty_pt(vmm,
					    pt, 0);
			}
			off += (uint64_t)count * NVGSP_GMMU_PT_PAGE_SIZE;
			continue;
		}

		pd0 = nvgsp_vmm_pd0_find_va(vmm, cur, &pd0_idx);
		if (pd0 != NULL &&
		    pd0->slot_state[pd0_idx] != NVGSP_VMM_PD0_SLOT_EMPTY) {
			if (preserve_target_pts || spt_idx != 0 ||
			    count != NVGSP_GMMU_SPT_ENTRIES)
				return (EBUSY);
			nvgsp_vmm_pd0_write_empty_slot(vmm->gsp, pd0,
			    pd0_idx);
			vmm->stats.pte_fast_clear_count++;
			vmm->stats.pte_fast_invalid_clear_count++;
			nvgsp_vmm_note_bulk_clear(vmm, NVGSP_GMMU_PD0_SHIFT,
			    1);
			nvgsp_vmm_note_clear_by_purpose(vmm, purpose,
			    NVGSP_GMMU_PD0_SHIFT, 1);
			vmm->stats.pte_leaf_clear_count[
			    nvgsp_vmm_page_shift_bucket(
			    NVGSP_GMMU_PD0_SHIFT)]++;
			nvgsp_vmm_release_pd0_if_empty(vmm, pd0);
		}
		off += (uint64_t)count * NVGSP_GMMU_PT_PAGE_SIZE;
	}
	return (0);
}

/*
 * nvgsp_vmm_write_invalid_preserve_sparse_spt_prepared_locked()
 *
 * Ownership:
 *   Borrows vmm and the caller-owned VA range.  Existing sparse regions remain
 *   owned by vmm; this helper only projects their target state into SPT PTEs
 *   while clearing valid mappings from the same range.
 *
 * Lifetime:
 *   The target range becomes invalid except where an already-linked sparse
 *   region covers it, in which case the corresponding 4 KiB leaf is written as
 *   sparse.  Empty PTs may be reclaimed only when no sparse state or sparse
 *   region still pins the PT window.
 *
 * Threading:
 *   Callers hold vmm->tok and are in a prepared commit section.  Live 2 MiB
 *   parent leaves must have been materialized before entry; encountering one
 *   is treated as a prepare/planner error and returned before mutation.
 */
static int
nvgsp_vmm_write_invalid_preserve_sparse_spt_prepared_locked(
    struct nvgsp_vmm *vmm, uint64_t va, uint64_t size)
{
	struct nvgsp_vmm_user_pt *pt;
	uint64_t off, cur, chunk, limit, run_size;
	uint64_t sparse_pte = nvgsp_pte_to_sparse();
	int err;

	if ((va | size) & (NVGSP_GMMU_PT_PAGE_SIZE - 1))
		return (EINVAL);

	err = nvgsp_vmm_check_unmap_valid_range_locked(vmm, va, size, 1,
	    NVGSP_GMMU_SPT_SHIFT);
	if (err != 0)
		return (err);

	for (off = 0; off < size;) {
		cur = va + off;
		chunk = nvgsp_vmm_user_pt_chunk_size(cur, size - off);
		limit = cur + chunk;
		pt = nvgsp_vmm_user_pt_find_va(vmm, cur);
		while (cur < limit) {
			int sparse;

			sparse = nvgsp_vmm_sparse_state_run_locked(vmm,
			    cur, limit, &run_size);
			if ((run_size & (NVGSP_GMMU_PT_PAGE_SIZE - 1)) != 0 ||
			    run_size == 0)
				return (EIO);
			if (pt == NULL && sparse)
				return (ENOENT);
			cur += run_size;
		}
		off += chunk;
	}

	for (off = 0; off < size;) {
		cur = va + off;
		chunk = nvgsp_vmm_user_pt_chunk_size(cur, size - off);
		limit = cur + chunk;
		pt = nvgsp_vmm_user_pt_find_va(vmm, cur);
		while (cur < limit) {
			uint32_t count, spt_idx;
			uint64_t pte;
			int sparse;

			sparse = nvgsp_vmm_sparse_state_run_locked(vmm,
			    cur, limit, &run_size);
			if ((run_size & (NVGSP_GMMU_PT_PAGE_SIZE - 1)) != 0 ||
			    run_size == 0)
				return (EIO);
			if (pt == NULL) {
				if (sparse)
					return (ENOENT);
				cur += run_size;
				continue;
			}

			pte = sparse ? sparse_pte : 0;
			spt_idx = nvgsp_vmm_spt_idx(cur);
			count = (uint32_t)(run_size / NVGSP_GMMU_PT_PAGE_SIZE);
			nvgsp_vmm_write_old_valid_pte_range(vmm, pt,
			    spt_idx, count, pte,
			    NVGSP_VMM_CLEAR_FINAL_INVALID);
			cur += run_size;
		}
		if (pt != NULL)
			nvgsp_vmm_reclaim_empty_pt(vmm, pt, 0);
		off += chunk;
	}
	return (0);
}

/*
 * nvgsp_vmm_write_invalid_lpt_prepared_locked()
 *
 * Ownership:
 *   Borrows vmm and rewrites only the target LPT/SPT page-table storage.  The
 *   enclosing remap plan owns mapping, BO, and sparse-region lifetime.
 *
 * Lifetime:
 *   The 64 KiB target leaves are written with the hardware invalid encoding.
 *   The explicit purpose decides whether that write is final invalid state or
 *   conflict resolution before a following target writer.  Empty child PTs may
 *   be reclaimed unless preserve_target_pts asks the backend to keep them for
 *   a following writer.
 *
 * Threading:
 *   Callers hold vmm->tok.  The helper is prepared-only and performs no lazy
 *   allocation or external waits.
 */
static int
nvgsp_vmm_write_invalid_lpt_prepared_locked(struct nvgsp_vmm *vmm,
    uint64_t va, uint64_t size, int preserve_target_pts,
    enum nvgsp_vmm_clear_purpose purpose)
{
	struct nvgsp_state *sc = vmm->gsp;
	uint64_t off;

	if ((va | size) & (NVGSP_GMMU_LPT_PAGE_SIZE - 1))
		return (EINVAL);

	for (off = 0; off < size;) {
		struct nvgsp_vmm_pd0 *pd0;
		struct nvgsp_vmm_user_pt *pt;
		uint64_t cur = va + off;
		uint32_t count, lpt_idx, pd0_idx;

		pt = nvgsp_vmm_user_pt_find_va(vmm, cur);
		if (pt == NULL) {
			pd0 = nvgsp_vmm_pd0_find_va(vmm, cur, &pd0_idx);
			if (pd0 != NULL && pd0->slot_state[pd0_idx] !=
			    NVGSP_VMM_PD0_SLOT_EMPTY)
				return (EBUSY);
			off += NVGSP_GMMU_LPT_PAGE_SIZE;
			continue;
		}

		lpt_idx = nvgsp_vmm_lpt_idx(cur);
		count = nvgsp_vmm_lpt_chunk_count(cur, size - off);
		nvgsp_vmm_clear_spt_for_lpt_invalid_range(vmm, pt,
		    lpt_idx, count, purpose);
		nvgsp_vmm_lpt_mark_range_state(pt, lpt_idx, count, 0,
		    0);
		nvgsp_bar_set_bar1_region64(sc,
		    pt->lpt.bar1_gva + (uint64_t)lpt_idx * 8, 0, count);
		vmm->stats.pte_fast_clear_count += count;
		vmm->stats.pte_fast_invalid_clear_count += count;
		nvgsp_vmm_note_bulk_clear(vmm, NVGSP_GMMU_LPT_SHIFT,
		    count);
		nvgsp_vmm_note_clear_by_purpose(vmm, purpose,
		    NVGSP_GMMU_LPT_SHIFT, count);
		vmm->stats.pte_leaf_clear_count[
		    nvgsp_vmm_page_shift_bucket(NVGSP_GMMU_LPT_SHIFT)] +=
		    count;
		if (!preserve_target_pts)
			nvgsp_vmm_reclaim_empty_pt(vmm, pt, 0);
		off += (uint64_t)count * NVGSP_GMMU_LPT_PAGE_SIZE;
	}
	return (0);
}

/*
 * nvgsp_vmm_write_invalid_pd0_prepared_locked()
 *
 * Ownership:
 *   Borrows vmm and rewrites only PD0 page-table ownership for full 2 MiB
 *   windows.  The caller owns mapping and sparse-region publication.
 *
 * Lifetime:
 *   A final-invalid call clears a PD0 valid/sparse leaf to empty.  A conflict
 *   call clears only child PT ownership that would block a following PD0 target
 *   writer; same-size PD0 leaf replacement is direct overwrite and therefore
 *   records a skip instead of writing empty first.  If preserve_target_pd0 is
 *   true, the PD0 page itself remains linked so the immediately following
 *   prepared PD0 writer can install new leaf state without allocating in
 *   commit.
 *
 * Threading:
 *   Callers hold vmm->tok.  This backend op performs deterministic BAR1 writes
 *   and page-table frees only; it does not allocate or wait on GPU work.
 */
static int
nvgsp_vmm_write_invalid_pd0_prepared_locked(struct nvgsp_vmm *vmm,
    uint64_t va, uint64_t size, int preserve_target_pd0,
    enum nvgsp_vmm_clear_purpose purpose)
{
	uint64_t off;
	uint64_t page_size = 1ULL << NVGSP_GMMU_PD0_SHIFT;

	if ((va | size) & (page_size - 1))
		return (EINVAL);

	for (off = 0; off < size; off += page_size) {
		struct nvgsp_vmm_pd0 *pd0;
		struct nvgsp_vmm_user_pt *pt;
		uint32_t pd0_idx;

		pt = nvgsp_vmm_user_pt_find_va(vmm, va + off);
		if (pt != NULL) {
			if (nvgsp_vmm_pt_has_sparse_region(vmm, pt))
				return (EBUSY);
			nvgsp_vmm_note_pt_skip_clear(vmm, pt, purpose);
			if (preserve_target_pd0)
				nvgsp_vmm_free_pt_preserve_pd0(vmm, pt);
			else
				nvgsp_vmm_free_pt(vmm, pt, 0);
			continue;
		}

		pd0 = nvgsp_vmm_pd0_find_va(vmm, va + off, &pd0_idx);
		if (pd0 == NULL ||
		    pd0->slot_state[pd0_idx] == NVGSP_VMM_PD0_SLOT_EMPTY)
			continue;
		if (pd0->slot_state[pd0_idx] == NVGSP_VMM_PD0_SLOT_CHILD)
			return (EIO);
		if (purpose == NVGSP_VMM_CLEAR_CONFLICT) {
			nvgsp_vmm_note_skip_clear(vmm, NVGSP_GMMU_PD0_SHIFT,
			    1);
			continue;
		}
		nvgsp_vmm_pd0_write_empty_slot(vmm->gsp, pd0, pd0_idx);
		vmm->stats.pte_fast_clear_count++;
		vmm->stats.pte_fast_invalid_clear_count++;
		nvgsp_vmm_note_bulk_clear(vmm, NVGSP_GMMU_PD0_SHIFT, 1);
		nvgsp_vmm_note_clear_by_purpose(vmm, purpose,
		    NVGSP_GMMU_PD0_SHIFT, 1);
		vmm->stats.pte_leaf_clear_count[
		    nvgsp_vmm_page_shift_bucket(NVGSP_GMMU_PD0_SHIFT)]++;
		if (!preserve_target_pd0)
			nvgsp_vmm_release_pd0_if_empty(vmm, pd0);
	}
	return (0);
}

static int
nvgsp_vmm_write_invalid_prepared_locked_purpose(struct nvgsp_vmm *vmm,
    uint64_t va, uint64_t size, uint8_t page_shift, int preserve_target_pts,
    enum nvgsp_vmm_clear_purpose purpose)
{
	if (page_shift == NVGSP_GMMU_SPT_SHIFT)
		return (nvgsp_vmm_write_invalid_spt_prepared_locked(vmm,
		    va, size, preserve_target_pts, purpose));
	if (page_shift == NVGSP_GMMU_LPT_SHIFT)
		return (nvgsp_vmm_write_invalid_lpt_prepared_locked(vmm,
		    va, size, preserve_target_pts, purpose));
	if (page_shift == NVGSP_GMMU_PD0_SHIFT) {
		return (nvgsp_vmm_write_invalid_pd0_prepared_locked(vmm,
		    va, size, preserve_target_pts, purpose));
	}
	return (EINVAL);
}

static int
nvgsp_vmm_write_invalid_prepared_locked(struct nvgsp_vmm *vmm,
    uint64_t va, uint64_t size, uint8_t page_shift, int preserve_target_pts)
{
	return (nvgsp_vmm_write_invalid_prepared_locked_purpose(vmm, va,
	    size, page_shift, preserve_target_pts,
	    NVGSP_VMM_CLEAR_FINAL_INVALID));
}

/*
 * nvgsp_vmm_check_clear_pd0_target_range_locked()
 *
 * Ownership:
 *   Borrows vmm and the caller-owned 2 MiB-aligned VA range.  It does not
 *   allocate page tables, write BAR1, mutate sparse regions, or retain
 *   pointers.
 *
 * Lifetime:
 *   The check is valid only while VM remap serialization is held until the
 *   matching clear_pd0_target writer runs.  A successful result means a direct
 *   2 MiB MAP target can clear any old valid 2 MiB leaf or whole child PT in
 *   the range without preserving lower-table storage.  When allow_sparse is
 *   true, sparse ownership is treated as already covered by a prepared sparse
 *   clear plan; other invariant failures are still reported.
 *
 * Threading:
 *   Caller holds vmm->tok for the prepared-state walk.  This is a read-only
 *   prepare/preflight helper for direct 2 MiB MAP.
 */
static int
nvgsp_vmm_check_clear_pd0_target_range_locked(struct nvgsp_vmm *vmm,
    uint64_t va, uint64_t size, int allow_sparse)
{
	uint64_t off;
	uint64_t page_size = 1ULL << NVGSP_GMMU_PD0_SHIFT;

	if ((va | size) & (page_size - 1))
		return (EINVAL);

	if (!allow_sparse && nvgsp_vmm_range_has_sparse_region(vmm, va,
	    size))
		return (EBUSY);

	for (off = 0; off < size; off += page_size) {
		struct nvgsp_vmm_pd0 *pd0;
		struct nvgsp_vmm_user_pt *pt;
		uint32_t pd0_idx;

		pt = nvgsp_vmm_user_pt_find_va(vmm, va + off);
		if (pt != NULL) {
			if (!allow_sparse && (pt->sparse_pte_count != 0 ||
			    pt->sparse_lpte_count != 0 ||
			    nvgsp_vmm_pt_has_sparse_region(vmm, pt)))
				return (EBUSY);
			continue;
		}

		pd0 = nvgsp_vmm_pd0_find_va(vmm, va + off, &pd0_idx);
		if (pd0 != NULL && pd0->slot_state[pd0_idx] ==
		    NVGSP_VMM_PD0_SLOT_CHILD)
			return (EIO);
	}
	return (0);
}

/*
 * nvgsp_vmm_check_clear_pd0_target_range()
 *
 * Ownership:
 *   Borrows vmm and the caller-owned 2 MiB-aligned VA range.  It does not
 *   allocate page tables, write BAR1, mutate sparse regions, or retain
 *   pointers.
 *
 * Lifetime:
 *   The check is valid only while VM remap serialization is held until the
 *   matching clear_pd0_target writer runs.  Sparse ownership is rejected here;
 *   callers that already own a prepared sparse-clear plan must use
 *   nvgsp_vmm_check_clear_pd0_target_range_allow_sparse().
 *
 * Threading:
 *   Acquires vmm->tok for a read-only prepared-state walk.
 */
int
nvgsp_vmm_check_clear_pd0_target_range(struct nvgsp_vmm *vmm,
    uint64_t va, uint64_t size)
{
	int err;

	lwkt_gettoken(&vmm->tok);
	err = nvgsp_vmm_check_clear_pd0_target_range_locked(vmm, va, size,
	    0);
	lwkt_reltoken(&vmm->tok);
	return (err);
}

/*
 * nvgsp_vmm_check_clear_pd0_target_range_allow_sparse()
 *
 * Ownership:
 *   Borrows vmm and the caller-owned direct 2 MiB MAP target.  It consumes no
 *   sparse-unmap plan; the caller owns that prepared plan and must commit it
 *   before clear_pd0_target_noflush().
 *
 * Lifetime:
 *   The successful result is valid only while VM remap serialization keeps the
 *   prepared sparse-clear plan and live VMM state paired.  It permits old sparse
 *   leaf state to exist during prepare, but still rejects malformed child-table
 *   ownership that sparse clear cannot repair.
 *
 * Threading:
 *   Acquires vmm->tok for a read-only prepared-state walk.  No allocation,
 *   PTE/PDE write, sparse-list mutation, or GPU wait occurs.
 */
int
nvgsp_vmm_check_clear_pd0_target_range_allow_sparse(
    struct nvgsp_vmm *vmm, uint64_t va, uint64_t size)
{
	int err;

	lwkt_gettoken(&vmm->tok);
	err = nvgsp_vmm_check_clear_pd0_target_range_locked(vmm, va, size,
	    1);
	lwkt_reltoken(&vmm->tok);
	return (err);
}

/*
 * nvgsp_vmm_clear_pd0_target_noflush()
 *
 * Ownership:
 *   Borrows vmm and consumes no external object ownership.  It clears only the
 *   caller's 2 MiB-aligned target windows so a following prepared PD0 writer
 *   can install valid_2m leaves in the same VM_BIND commit.
 *
 * Lifetime:
 *   Any freed child PTs are removed from vmm ownership immediately.  The PD0
 *   parent page is retained so the following prepared PD0 writer can install
 *   the direct 2 MiB target without allocating in commit.  Hardware visibility
 *   of the clear still belongs to the caller's final flush/TLB invalidate
 *   boundary.
 *
 * Threading:
 *   Acquires vmm->tok and performs no allocation, GEM lookup, BO pin, user
 *   copy, or GPU wait.  Sparse-region replacement is deliberately rejected:
 *   direct 2 MiB MAP must first have an explicit sparse cleanup plan.
 */
int
nvgsp_vmm_clear_pd0_target_noflush(struct nvgsp_vmm *vmm,
    uint64_t va, uint64_t size)
{
	int err;

	if ((va | size) & ((1ULL << NVGSP_GMMU_PD0_SHIFT) - 1))
		return (EINVAL);

	lwkt_gettoken(&vmm->tok);
	if (nvgsp_vmm_range_has_sparse_region(vmm, va, size)) {
		lwkt_reltoken(&vmm->tok);
		return (EBUSY);
	}
	err = nvgsp_vmm_write_invalid_prepared_locked_purpose(vmm, va,
	    size, NVGSP_GMMU_PD0_SHIFT, 1,
	    NVGSP_VMM_CLEAR_CONFLICT);
	lwkt_reltoken(&vmm->tok);
	return (err);
}

/*
 * nvgsp_vmm_check_unmap_valid_range()
 *
 * Ownership:
 *   Borrows vmm and the caller-owned VA range.  It never mutates hardware
 *   PTEs, page-table ownership, or sparse-region records.
 *
 * Lifetime:
 *   The caller must keep VM remap serialization until the corresponding
 *   unmap_valid writer runs.  A successful check proves the page-shift-aware
 *   writer will not encounter a partial parent leaf, an unpreservable child
 *   table, or sparse-region ownership that would fail after earlier clear
 *   chunks have already committed.
 *
 * Threading:
 *   Acquires vmm->tok for the direct lookup/state walk.  This is a prepare /
 *   pre-commit gate for DRM remove_range().
 */
int
nvgsp_vmm_check_unmap_valid_range_page(struct nvgsp_vmm *vmm,
    uint64_t va, uint64_t size, int preserve_target_pts,
    uint8_t preserve_page_shift)
{
	int err;

	lwkt_gettoken(&vmm->tok);
	err = nvgsp_vmm_check_unmap_valid_range_locked(vmm, va, size,
	    preserve_target_pts, preserve_page_shift);
	lwkt_reltoken(&vmm->tok);
	return (err);
}

static int
nvgsp_vmm_check_unmap_valid_range(struct nvgsp_vmm *vmm, uint64_t va,
    uint64_t size, int preserve_target_pts)
{
	return (nvgsp_vmm_check_unmap_valid_range_page(vmm, va, size,
	    preserve_target_pts, NVGSP_GMMU_SPT_SHIFT));
}

int
nvgsp_vmm_unmap_valid_page_noflush(struct nvgsp_vmm *vmm, uint64_t va,
    uint64_t size, uint8_t page_shift)
{
	int err;

	if ((va | size) & (NVGSP_GMMU_PT_PAGE_SIZE - 1))
		return (EINVAL);

	lwkt_gettoken(&vmm->tok);
	if (!nvgsp_vmm_range_has_sparse_region(vmm, va, size)) {
		err = nvgsp_vmm_write_invalid_prepared_locked(vmm, va,
		    size, page_shift, 0);
		if (err != 0) {
			lwkt_reltoken(&vmm->tok);
			return (err);
		}
	} else {
		err = nvgsp_vmm_write_invalid_preserve_sparse_spt_prepared_locked(
		    vmm, va, size);
		if (err != 0) {
			lwkt_reltoken(&vmm->tok);
			return (err);
		}
	}
	lwkt_reltoken(&vmm->tok);
	return (0);
}

static int
nvgsp_vmm_unmap_valid_noflush(struct nvgsp_vmm *vmm, uint64_t va,
    uint64_t size)
{
	return (nvgsp_vmm_unmap_valid_page_noflush(vmm, va, size,
	    NVGSP_GMMU_SPT_SHIFT));
}

/*
 * nvgsp_vmm_unmap_valid_preserve_page_noflush()
 *
 * Ownership:
 *   Borrows vmm and the caller-owned VA range.  It consumes no sparse-region
 *   ownership and does not allocate or free page-table pages.
 *
 * Lifetime:
 *   This final-invalid helper keeps the target storage selected by
 *   preserve_page_shift linked for a caller that must retain prepared
 *   page-table storage after clearing valid leaves.  Overwrite-to-valid or
 *   overwrite-to-sparse callers must use the conflict-preserve wrapper so
 *   counters and trace do not report a semantic unmap.
 *
 * Threading:
 *   Acquires vmm->tok while writing PTEs/PDEs.  The helper is prepared-only:
 *   all required target storage must already exist before it is called.
 */
int
nvgsp_vmm_unmap_valid_preserve_page_noflush(struct nvgsp_vmm *vmm,
    uint64_t va, uint64_t size, uint8_t preserve_page_shift)
{
	int err;

	if ((va | size) & (NVGSP_GMMU_PT_PAGE_SIZE - 1))
		return (EINVAL);

	lwkt_gettoken(&vmm->tok);
	err = nvgsp_vmm_write_invalid_prepared_locked(vmm, va, size,
	    preserve_page_shift, 1);
	lwkt_reltoken(&vmm->tok);
	return (err);
}

/*
 * nvgsp_vmm_clear_conflict_preserve_page_noflush()
 *
 * Ownership:
 *   Borrows vmm and the caller-owned VA range.  It clears only live page-table
 *   state that conflicts with a final valid or sparse target leaf; it consumes
 *   no BO, mapping, or sparse-region ownership.
 *
 * Lifetime:
 *   Target PT/PD0 storage remains linked for the following prepared writer in
 *   the same remap commit.  The clear is not a semantic unmap: visibility is
 *   paired with the caller's final install and TLB invalidate.
 *
 * Threading:
 *   Acquires vmm->tok while writing PTEs/PDEs.  No allocation, user lookup, or
 *   GPU fence wait occurs in this prepared commit helper.
 */
int
nvgsp_vmm_clear_conflict_preserve_page_noflush(struct nvgsp_vmm *vmm,
    uint64_t va, uint64_t size, uint8_t preserve_page_shift)
{
	int err;

	if ((va | size) & (NVGSP_GMMU_PT_PAGE_SIZE - 1))
		return (EINVAL);

	lwkt_gettoken(&vmm->tok);
	err = nvgsp_vmm_write_invalid_prepared_locked_purpose(vmm, va,
	    size, preserve_page_shift, 1, NVGSP_VMM_CLEAR_CONFLICT);
	lwkt_reltoken(&vmm->tok);
	return (err);
}

static int
nvgsp_vmm_unmap_valid_preserve_pt_noflush(struct nvgsp_vmm *vmm,
    uint64_t va, uint64_t size)
{
	return (nvgsp_vmm_unmap_valid_preserve_page_noflush(vmm, va,
	    size, NVGSP_GMMU_SPT_SHIFT));
}

int
nvgsp_vmm_unmap(struct nvgsp_vmm *vmm, uint64_t va, uint64_t size)
{
	int err = nvgsp_vmm_unmap_noflush(vmm, va, size);

	if (err == 0)
		nvgsp_vmm_flush(vmm);
	return (err);
}

static void
nvgsp_vmm_snapshot(struct nvgsp_vmm *vmm, uint32_t *pd0_count,
    uint32_t *pt_count, uint64_t *valid_pte_count,
    uint32_t *sparse_region_count)
{
	struct nvgsp_vmm_pd0 *pd0;
	struct nvgsp_vmm_user_pt *pt;
	struct nvgsp_vmm_sparse_region *region;

	*pd0_count = 0;
	*pt_count = 0;
	*valid_pte_count = 0;
	*sparse_region_count = 0;
	if (vmm == NULL)
		return;

	lwkt_gettoken(&vmm->tok);
	LIST_FOREACH(pd0, &vmm->user_pd0_pages, link)
		(*pd0_count)++;
	LIST_FOREACH(pt, &vmm->user_pt_pages, link) {
		(*pt_count)++;
		*valid_pte_count += pt->valid_pte_count +
		    (uint64_t)pt->valid_lpte_count *
		    NVGSP_GMMU_LPT_SPTE_COUNT;
	}
	LIST_FOREACH(region, &vmm->sparse_regions, link)
		(*sparse_region_count)++;
	lwkt_reltoken(&vmm->tok);
}

static int
nvgsp_vmm_copy_pdes(struct nvgsp_vmm *vmm)
{
	struct NV90F1_CTRL_VASPACE_COPY_SERVER_RESERVED_PDES_PARAMS *ctrl;
	void *p;
	int err;

	ctrl = nvgsp_rm_get_ctrl(&vmm->vaspace,
	    NV90F1_CTRL_CMD_VASPACE_COPY_SERVER_RESERVED_PDES,
	    sizeof(*ctrl));
	if (ctrl == NULL)
		return (ENOMEM);

	ctrl->hSubDevice = 0;
	ctrl->subDeviceId = 0;
	ctrl->pageSize = 1ULL << 29;	/* 512 MiB — the leaf for PD1 */
	ctrl->virtAddrLo = vmm->rm_va_base;
	ctrl->virtAddrHi = vmm->rm_va_base + vmm->rm_va_size - 1;
	ctrl->numLevelsToCopy = 3;

	/* PD3 — root. Holds 4 entries of 8 bytes each (2-bit index). */
	ctrl->levels[0].physAddress = (uint64_t)vmm->pt[0].page.vram_paddr;
	ctrl->levels[0].size        = (1ULL << 2) * 8;	/* 32 bytes used */
	ctrl->levels[0].aperture    = NV_COPY_PDE_APERTURE_VIDMEM;
	ctrl->levels[0].pageShift   = 47;

	/* PD2 — 512 entries × 8 bytes = 4 KiB. */
	ctrl->levels[1].physAddress = (uint64_t)vmm->pt[1].page.vram_paddr;
	ctrl->levels[1].size        = (1ULL << 9) * 8;	/* 4096 */
	ctrl->levels[1].aperture    = NV_COPY_PDE_APERTURE_VIDMEM;
	ctrl->levels[1].pageShift   = 38;

	/* PD1 — 512 entries × 8 bytes = 4 KiB. */
	ctrl->levels[2].physAddress = (uint64_t)vmm->pt[2].page.vram_paddr;
	ctrl->levels[2].size        = (1ULL << 9) * 8;	/* 4096 */
	ctrl->levels[2].aperture    = NV_COPY_PDE_APERTURE_VIDMEM;
	ctrl->levels[2].pageShift   = 29;

	p = ctrl;
	err = nvgsp_rm_read_ctrl(&vmm->vaspace, &p, 0);
	if (err != 0) {
		nvgpu_log(NVGPU_LOG_DEBUG,
		    "gsp_rm: VASPACE_COPY_SERVER_RESERVED_PDES failed err=%d\n",
		    err);
		return (err);
	}
	nvgpu_log(NVGPU_LOG_DEBUG,
	    "gsp_rm: COPY_SERVER_RESERVED_PDES ok (va=0x%llx+0x%llx, "
	    "PD3=0x%llx PD2=0x%llx PD1=0x%llx)\n",
	    (unsigned long long)vmm->rm_va_base,
	    (unsigned long long)vmm->rm_va_size,
	    (unsigned long long)vmm->pt[0].page.vram_paddr,
	    (unsigned long long)vmm->pt[1].page.vram_paddr,
	    (unsigned long long)vmm->pt[2].page.vram_paddr);
	return (0);
}

static int
nvgsp_vmm_ctor(struct nvgsp_state *sc, uint32_t client_handle,
    struct nvgsp_vmm *vmm, bool external)
{
	int err, i;

	memset(vmm, 0, sizeof(*vmm));
	vmm->gsp = sc;
	vmm->rm_va_base = NVGSP_VMM_RM_BASE;
	vmm->rm_va_size = NVGSP_VMM_RM_SIZE;
	lwkt_token_init(&vmm->tok, "nvgsp-vmm");
	LIST_INIT(&vmm->user_pd1_pages);
	LIST_INIT(&vmm->user_pd0_pages);
	LIST_INIT(&vmm->user_pt_pages);
	LIST_INIT(&vmm->sparse_regions);
	for (i = 0; i < NVGSP_VMM_PD0_HASH_SIZE; i++)
		LIST_INIT(&vmm->user_pd0_lookup[i]);
	for (i = 0; i < NVGSP_VMM_USER_PT_HASH_SIZE; i++)
		LIST_INIT(&vmm->user_pt_lookup[i]);

	err = nvgsp_dma_alloc_dmamem(sc, NVGSP_GMMU_PT_PAGE_SIZE,
	    NVGSP_GMMU_PT_PAGE_SIZE, &vmm->sparse_page);
	if (err != 0)
		return (err);

	/* 1) Client + device + subdevice. */
	err = nvgsp_rm_construct_client(sc, client_handle, &vmm->client);
	if (err != 0)
		goto fail_sparse_page;
	err = nvgsp_rm_construct_device(&vmm->client, &vmm->device);
	if (err != 0)
		goto fail_client;

	/* 2) Three root VRAM PT pages: PD3, PD2, PD1. */
	for (i = 0; i < 3; i++) {
		err = nvgsp_vmm_pt_alloc(sc, &vmm->pt[i]);
		if (err != 0) {
			nvgpu_log(NVGPU_LOG_DEBUG,
			    "gsp_rm: PT page %d alloc failed\n", i);
			goto fail_pt;
		}
	}

	/* 3) Link PD3[0] to PD2 and PD2[0] to PD1 through BAR1.
	 * The root pages live in VRAM, so the GMMU PDE aperture is VIDMEM.
	 * RM owns this chain for kernel/golden VMMs; user VMMs publish it as
	 * their externally-owned PDB. */
	nvgsp_bar_wr64_bar1(sc, vmm->pt[0].page.bar1_gva + 0,
	    nvgsp_pde_to_vram(vmm->pt[1].page.vram_paddr));
	nvgsp_bar_wr64_bar1(sc, vmm->pt[1].page.bar1_gva + 0,
	    nvgsp_pde_to_vram(vmm->pt[2].page.vram_paddr));

	nvgpu_log(NVGPU_LOG_DEBUG,
	    "gsp_rm: PT chain (VRAM) PD3=0x%llx@bar1=0x%llx PD2=0x%llx@bar1=0x%llx PD1=0x%llx@bar1=0x%llx\n",
	    (unsigned long long)vmm->pt[0].page.vram_paddr,
	    (unsigned long long)vmm->pt[0].page.bar1_gva,
	    (unsigned long long)vmm->pt[1].page.vram_paddr,
	    (unsigned long long)vmm->pt[1].page.bar1_gva,
	    (unsigned long long)vmm->pt[2].page.vram_paddr,
	    (unsigned long long)vmm->pt[2].page.bar1_gva);

	/* 4) Allocate an RM VAS with either RM or driver-owned page tables. */
	{
		struct nvgsp_vaspace_params *args;

		args = nvgsp_rm_get_alloc(&vmm->device.object,
		    nvgsp_rm_child_handle(&vmm->client, NVGSP_RM_VASPACE),
		    FERMI_VASPACE_A, sizeof(*args), &vmm->vaspace);
		if (args == NULL) {
			err = ENOMEM;
			goto fail_pt;
		}
		args->index = 0;
		args->flags = external ? NVGSP_VASPACE_FLAG_IS_EXTERNALLY_OWNED : 0;
		err = nvgsp_rm_write_alloc(&vmm->vaspace, args);
		if (err != 0) {
			nvgpu_log(NVGPU_LOG_DEBUG,
			    "gsp_rm: FERMI_VASPACE_A alloc failed err=%d\n",
			    err);
			goto fail_pt;
		}
	}

	/* 5) Tell RM whether it owns the PDB or must use the driver's root. */
	if (external) {
		struct nvgsp_dma_set_page_directory_params *ctrl;

		ctrl = nvgsp_rm_get_ctrl(&vmm->device.object,
		    NV0080_CTRL_CMD_DMA_SET_PAGE_DIRECTORY, sizeof(*ctrl));
		if (ctrl == NULL) {
			err = ENOMEM;
			goto fail_vaspace;
		}
		memset(ctrl, 0, sizeof(*ctrl));
		ctrl->phys_address = vmm->pt[0].page.vram_paddr;
		ctrl->num_entries = NVGSP_GMMU_PD3_ENTRIES;
		ctrl->flags = NVGSP_DMA_SET_PDB_FLAGS_APERTURE_VIDMEM;
		ctrl->h_vaspace = vmm->vaspace.handle;
		err = nvgsp_rm_write_ctrl(&vmm->device.object, ctrl);
		if (err != 0)
			goto fail_vaspace;
		vmm->external_page_directory = 1;
	} else {
		err = nvgsp_vmm_copy_pdes(vmm);
		if (err != 0)
			goto fail_vaspace;
	}

	nvgpu_log(NVGPU_LOG_DEBUG,
	    "gsp_rm: VMM ready (client=0x%x device=0x%x vaspace=0x%x)\n",
	    vmm->client.object.handle, vmm->device.object.handle,
	    vmm->vaspace.handle);

	/* Allocate TURING_USERMODE_A at device level (nouveau allocates this
	 * once at drm init). GSP may gate doorbell delivery on its presence. */
	{
		void *up = nvgsp_rm_get_alloc(&vmm->device.subdevice,
		    nvgsp_rm_child_handle(&vmm->client, NVGSP_RM_USERMODE),
		    TURING_USERMODE_A, 0, &vmm->usermode);
		if (up != NULL) {
			int uerr = nvgsp_rm_write_alloc(&vmm->usermode, up);
			nvgpu_log(NVGPU_LOG_DEBUG,
			    "gsp_rm: TURING_USERMODE_A handle=0x%x err=%d (device-level)\n",
			    vmm->usermode.handle, uerr);
			/* If GSP did not publish the USERMODE class id, seed it before channels use doorbells. */
			if (nvgsp_rd32(sc, 0xbb0000) == 0)
				nvgsp_wr32(sc, 0xbb0000, 0xc461u);
		}
	}

	return (0);

fail_vaspace:
	if (vmm->external_page_directory) {
		struct nvgsp_dma_unset_page_directory_params *ctrl;

		ctrl = nvgsp_rm_get_ctrl(&vmm->device.object,
		    NV0080_CTRL_CMD_DMA_UNSET_PAGE_DIRECTORY, sizeof(*ctrl));
		if (ctrl != NULL) {
			memset(ctrl, 0, sizeof(*ctrl));
			ctrl->h_vaspace = vmm->vaspace.handle;
			(void)nvgsp_rm_write_ctrl(&vmm->device.object, ctrl);
		}
		vmm->external_page_directory = 0;
	}
	nvgsp_rm_free(&vmm->vaspace);
fail_pt:
	for (i = 0; i < 3; i++)
		nvgsp_vmm_pt_free(vmm->gsp, &vmm->pt[i]);
	nvgsp_rm_destroy_device(&vmm->device);
fail_client:
	nvgsp_rm_destroy_client(&vmm->client);
fail_sparse_page:
	nvgsp_dma_free_dmamem(sc, &vmm->sparse_page);
	return (err);
}

int
nvgsp_vmm_set_kernel_va_range(struct nvgsp_vmm *vmm, uint64_t addr,
    uint64_t size)
{
	if (vmm == NULL || addr == 0 || size == 0 ||
	    addr > UINT64_MAX - size ||
	    ((addr | size) & (NVGSP_GMMU_PT_PAGE_SIZE - 1)) != 0)
		return (EINVAL);

	lwkt_gettoken(&vmm->tok);
	if (vmm->kernel_va_ready) {
		if (vmm->kernel_va_addr == addr && vmm->kernel_va_size == size) {
			lwkt_reltoken(&vmm->tok);
			return (0);
		}
		lwkt_reltoken(&vmm->tok);
		return (EBUSY);
	}
	drm_mm_init(&vmm->kernel_va_mm, addr, size);
	vmm->kernel_va_addr = addr;
	vmm->kernel_va_size = size;
	vmm->kernel_va_ready = 1;
	lwkt_reltoken(&vmm->tok);
	return (0);
}

int
nvgsp_vmm_alloc_kernel_va(struct nvgsp_vmm *vmm, uint64_t size,
    uint64_t alignment, struct drm_mm_node *node)
{
	int error;

	if (vmm == NULL || node == NULL || size == 0 ||
	    (size & (NVGSP_GMMU_PT_PAGE_SIZE - 1)) != 0 ||
	    alignment == 0 ||
	    (alignment & (NVGSP_GMMU_PT_PAGE_SIZE - 1)) != 0)
		return (EINVAL);

	lwkt_gettoken(&vmm->tok);
	if (!vmm->kernel_va_ready) {
		lwkt_reltoken(&vmm->tok);
		return (ENXIO);
	}
	error = drm_mm_insert_node_in_range(&vmm->kernel_va_mm, node, size,
	    alignment, 0, vmm->kernel_va_addr,
	    vmm->kernel_va_addr + vmm->kernel_va_size, DRM_MM_INSERT_LOW);
	lwkt_reltoken(&vmm->tok);
	return (error < 0 ? -error : error);
}

void
nvgsp_vmm_free_kernel_va(struct nvgsp_vmm *vmm, struct drm_mm_node *node)
{
	if (vmm == NULL || node == NULL || !drm_mm_node_allocated(node))
		return;
	lwkt_gettoken(&vmm->tok);
	if (drm_mm_node_allocated(node))
		drm_mm_remove_node(node);
	lwkt_reltoken(&vmm->tok);
}

static void
nvgsp_vmm_dtor(struct nvgsp_vmm *vmm)
{
	struct nvgsp_vmm_user_pt *pt;
	struct nvgsp_vmm_pd0 *pd0;
	struct nvgsp_vmm_pd1 *pd1;
	struct nvgsp_vmm_sparse_region *region;
	int i;

	if (vmm->external_page_directory) {
		struct nvgsp_dma_unset_page_directory_params *ctrl;

		ctrl = nvgsp_rm_get_ctrl(&vmm->device.object,
		    NV0080_CTRL_CMD_DMA_UNSET_PAGE_DIRECTORY, sizeof(*ctrl));
		if (ctrl != NULL) {
			memset(ctrl, 0, sizeof(*ctrl));
			ctrl->h_vaspace = vmm->vaspace.handle;
			(void)nvgsp_rm_write_ctrl(&vmm->device.object, ctrl);
		}
		vmm->external_page_directory = 0;
	}
	while ((region = LIST_FIRST(&vmm->sparse_regions)) != NULL) {
		LIST_REMOVE(region, link);
		_kfree(region, M_NVGSP_VMM);
	}
	while ((pt = LIST_FIRST(&vmm->user_pt_pages)) != NULL) {
		LIST_REMOVE(pt, lookup_link);
		LIST_REMOVE(pt, link);
		nvgsp_bar_free_bar1_page(vmm->gsp, &pt->spt);
		nvgsp_bar_free_bar1_page(vmm->gsp, &pt->lpt);
		_kfree(pt, M_NVGSP_VMM);
	}
	while ((pd0 = LIST_FIRST(&vmm->user_pd0_pages)) != NULL) {
		LIST_REMOVE(pd0, lookup_link);
		LIST_REMOVE(pd0, link);
		nvgsp_bar_free_bar1_page(vmm->gsp, &pd0->page);
		_kfree(pd0, M_NVGSP_VMM);
	}
	while ((pd1 = LIST_FIRST(&vmm->user_pd1_pages)) != NULL) {
		LIST_REMOVE(pd1, link);
		nvgsp_bar_free_bar1_page(vmm->gsp, &pd1->page);
		_kfree(pd1, M_NVGSP_VMM);
	}
	if (vmm->kernel_va_ready) {
		KASSERT(drm_mm_clean(&vmm->kernel_va_mm),
		    ("destroying VMM with live kernel VA nodes"));
		drm_mm_takedown(&vmm->kernel_va_mm);
		vmm->kernel_va_ready = 0;
	}
	if (vmm->usermode.handle != 0)
		nvgsp_rm_free(&vmm->usermode);
	if (vmm->vaspace.handle != 0)
		nvgsp_rm_free(&vmm->vaspace);
	for (i = 0; i < 3; i++)
		nvgsp_vmm_pt_free(vmm->gsp, &vmm->pt[i]);
	nvgsp_dma_free_dmamem(vmm->gsp, &vmm->sparse_page);
	nvgsp_rm_destroy_device(&vmm->device);
	nvgsp_rm_destroy_client(&vmm->client);
}

int
nvgsp_vmm_init_kernel(struct nvgpu_device *gpu)
{
	struct nvgsp_state *gsp = nvgsp_state_get(gpu);
	int error;

	if (gsp == NULL)
		return (ENXIO);
	if (gsp->kernel_vmm != NULL)
		return (0);
	gsp->kernel_vmm = kmalloc(sizeof(*gsp->kernel_vmm), M_NVGSP_VMM,
	    M_WAITOK | M_ZERO);
	error = nvgsp_vmm_ctor(gsp, 0xc1d00001u, gsp->kernel_vmm, false);
	if (error != 0) {
		_kfree(gsp->kernel_vmm, M_NVGSP_VMM);
		gsp->kernel_vmm = NULL;
	}
	return (error);
}

void
nvgsp_vmm_fini_kernel(struct nvgpu_device *gpu)
{
	struct nvgsp_state *gsp = nvgsp_state_get(gpu);

	if (gsp == NULL || gsp->kernel_vmm == NULL)
		return;
	nvgsp_vmm_dtor(gsp->kernel_vmm);
	_kfree(gsp->kernel_vmm, M_NVGSP_VMM);
	gsp->kernel_vmm = NULL;
}

int
nvgsp_vmm_create_golden(struct nvgpu_device *gpu)
{
	struct nvgsp_state *gsp = nvgsp_state_get(gpu);
	int error;

	if (gsp == NULL)
		return (ENXIO);
	if (gsp->golden_vmm != NULL)
		return (0);
	gsp->golden_vmm = kmalloc(sizeof(*gsp->golden_vmm), M_NVGSP_VMM,
	    M_WAITOK | M_ZERO);
	error = nvgsp_vmm_ctor(gsp, 0xc1d00002u, gsp->golden_vmm, false);
	if (error != 0) {
		_kfree(gsp->golden_vmm, M_NVGSP_VMM);
		gsp->golden_vmm = NULL;
	}
	return (error);
}

void
nvgsp_vmm_destroy_golden(struct nvgpu_device *gpu)
{
	struct nvgsp_state *gsp = nvgsp_state_get(gpu);

	if (gsp == NULL || gsp->golden_vmm == NULL)
		return;
	nvgsp_vmm_dtor(gsp->golden_vmm);
	_kfree(gsp->golden_vmm, M_NVGSP_VMM);
	gsp->golden_vmm = NULL;
}

int
nvgsp_vmm_create_user(struct nvgpu_device *gpu, uint32_t client_handle,
    uint64_t kernel_va_addr, uint64_t kernel_va_size,
    struct nvgsp_vmm **out)
{
	struct nvgsp_state *gsp = nvgsp_state_get(gpu);
	struct nvgsp_vmm *vmm;
	bool constructed;
	int error;

	if (gsp == NULL || out == NULL)
		return (EINVAL);
	vmm = kmalloc(sizeof(*vmm), M_NVGSP_VMM, M_WAITOK | M_ZERO);
	constructed = false;
	lwkt_gettoken(&gsp->gsp_tok);
	error = nvgsp_vmm_ctor(gsp, client_handle, vmm, true);
	if (error == 0) {
		constructed = true;
		if (kernel_va_addr != 0 || kernel_va_size != 0)
			error = nvgsp_vmm_set_kernel_va_range(vmm, kernel_va_addr,
			    kernel_va_size);
	}
	if (error != 0 && constructed)
		nvgsp_vmm_dtor(vmm);
	lwkt_reltoken(&gsp->gsp_tok);
	if (error != 0) {
		_kfree(vmm, M_NVGSP_VMM);
		return (error);
	}
	*out = vmm;
	return (0);
}

void
nvgsp_vmm_destroy_user(struct nvgsp_vmm *vmm)
{
	struct nvgsp_state *gsp;

	if (vmm == NULL)
		return;
	gsp = vmm->gsp;
	if (gsp != NULL)
		lwkt_gettoken(&gsp->gsp_tok);
	nvgsp_vmm_dtor(vmm);
	if (gsp != NULL)
		lwkt_reltoken(&gsp->gsp_tok);
	_kfree(vmm, M_NVGSP_VMM);
}

int
nvgsp_vmm_map_submit_pages(struct nvgpu_device *gpu)
{
	(void)gpu;
	return (0);
}
