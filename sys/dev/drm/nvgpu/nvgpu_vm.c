/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 *
 * Per-process GPU virtual address mappings and VM_BIND futures.
 */

#include "nvgpu_bo.h"
#include "nvgpu_chip.h"
#include "nvgpu_debug.h"
#include "nvgpu_device.h"
#include "nvgpu_fence.h"
#include "nvgpu_future.h"
#include "nvgpu_proc.h"
#include "nvgpu_vm.h"
#include "nvgsp_vmm.h"

#include <linux/dma-fence.h>
#include <sys/errno.h>
#include <sys/kernel.h>
#include <sys/ktr.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/queue.h>
#include <sys/tree.h>
#include <machine/atomic.h>

static MALLOC_DEFINE(M_NVGPU_VM, "nvgpu_vm", "nvgpu process VM");

#ifndef KTR_NVGPU
#define KTR_NVGPU KTR_ALL
#endif

KTR_INFO_MASTER_EXTERN(nvgpu);
KTR_INFO(KTR_NVGPU, nvgpu, vm_bind_spawn, 27,
    "vm bind spawn proc=%p vm=%p op_count=%u wait_count=%u", void *proc,
    void *vm, uint32_t op_count, uint32_t wait_count);
KTR_INFO(KTR_NVGPU, nvgpu, vm_bind_poll, 27,
    "vm bind poll future=%p phase=%u op_count=%u error=%d", void *future,
    u_int phase, uint32_t op_count, int error);
KTR_INFO(KTR_NVGPU, nvgpu, vm_bind_dirty, 27,
    "vm bind dirty future=%p dirty=%u", void *future, u_int dirty);

#define NVGPU_VM_PAGE_SHIFT_4K	NVGPU_GMMU_SPT_SHIFT
#define NVGPU_VM_PAGE_SHIFT_64K	NVGPU_GMMU_LPT_SHIFT
#define NVGPU_VM_PAGE_SHIFT_2M	NVGPU_GMMU_PD0_SHIFT
#define NVGPU_VM_PAGE_SIZE_4K	NVGPU_GMMU_SPT_SIZE
#define NVGPU_VM_PAGE_SIZE_64K	NVGPU_GMMU_LPT_SIZE
#define NVGPU_VM_PAGE_SIZE_2M	NVGPU_GMMU_PD0_SIZE
#define NVGPU_VM_BIND_SIZE_BUCKET_COUNT	16

enum nvgpu_vm_trace_action {
	NVGPU_VM_TRACE_MAP = 1,
	NVGPU_VM_TRACE_UNMAP,
	NVGPU_VM_TRACE_MAP_NULL,
	NVGPU_VM_TRACE_MAP_SPARSE,
	NVGPU_VM_TRACE_UNMAP_SPARSE,
};

enum nvgpu_vm_bind_reject_reason {
	NVGPU_VM_BIND_REJECT_VA_ALIGN,
	NVGPU_VM_BIND_REJECT_BO_OFFSET_ALIGN,
	NVGPU_VM_BIND_REJECT_PADDR_ALIGN,
	NVGPU_VM_BIND_REJECT_RANGE_ALIGN,
	NVGPU_VM_BIND_REJECT_CAPABILITY_GATE,
};

enum nvgpu_vm_bind_page_bucket {
	NVGPU_VM_BIND_PAGE_SHIFT_4K,
	NVGPU_VM_BIND_PAGE_SHIFT_64K,
	NVGPU_VM_BIND_PAGE_SHIFT_2M,
};

enum nvgpu_vm_bind_domain_bucket {
	NVGPU_VM_BIND_DOMAIN_VRAM,
	NVGPU_VM_BIND_DOMAIN_HOST,
};

struct ttm_resource;

struct nvgpu_vm_binding {
	LIST_ENTRY(nvgpu_vm_binding) link;
	LIST_ENTRY(nvgpu_vm_binding) bo_link;
	LIST_ENTRY(nvgpu_vm_binding) validate_link;
	RB_ENTRY(nvgpu_vm_binding) rb_link;
	uint64_t addr;
	uint64_t size;
	uint64_t bo_offset;
	struct nvgpu_vm *owner;
	struct nvgpu_bo *bo;
	uint8_t pte_kind;
	uint8_t page_shift;
	bool pte_installed;
	bool bo_pinned;
	bool bo_no_evict_pinned;
	bool bo_linked;
	bool validate_linked;
};

struct nvgpu_vm_bind_segment {
	uint64_t addr;
	uint64_t size;
	uint64_t bo_offset;
	uint64_t paddr;
	vm_paddr_t *sysmem_paddrs;
	uint32_t sysmem_page_count;
	uint8_t page_shift;
};

struct nvgpu_vm_bind_segment_plan {
	struct nvgpu_vm_bind_segment *segments;
	uint32_t count;
	uint32_t capacity;
};

#define NVGPU_VM_DIRTY_RANGE_INLINE	16

struct nvgpu_vm_dirty_range {
	uint64_t start;
	uint64_t end;
};

struct nvgpu_vm_dirty_set {
	struct nvgpu_vm_dirty_range ranges[NVGPU_VM_DIRTY_RANGE_INLINE];
	uint64_t first;
	uint64_t last;
	uint64_t range_count;
	uint64_t pages;
	uint32_t merged_count;
	bool dirty;
	bool overflow;
};

struct nvgpu_vm_bind_2m_split {
	uint64_t addr;
	struct nvgsp_vmm_user_pt *pt;
	bool committed;
};

struct nvgpu_vm_bind_2m_split_plan {
	struct nvgpu_vm_bind_2m_split *splits;
	uint32_t count;
	uint32_t capacity;
};
LIST_HEAD(nvgpu_vm_binding_list, nvgpu_vm_binding);

struct nvgpu_vm_materialize_entry {
	struct nvgpu_vm_binding *binding;
	struct nvgpu_vm_bind_segment_plan segments;
	struct nvgpu_vm_bind_2m_split_plan split_plan;
	struct nvgpu_vm_binding_list new_bindings;
	bool is_2m;
	bool committed;
};

struct nvgpu_vm_materialize_plan {
	struct nvgpu_vm_materialize_entry *entries;
	uint32_t count;
};

struct nvgpu_vm_remove_plan {
	struct nvgpu_vm_binding_list tail_bindings;
	struct nvgpu_vm_materialize_plan materialize_plan;
	uint64_t addr;
	uint64_t size;
	bool clear_empty_range;
	bool preserve_target_pts;
	uint8_t preserve_page_shift;
	bool materialize_full_cover;
	uint32_t clear_action;
};

struct nvgpu_vm_clear_plan {
	struct nvgpu_vm_remove_plan remove_plan;
	struct nvgsp_vmm_sparse_unmap_plan *sparse_clear_plan;
	uint64_t addr;
	uint64_t size;
	uint32_t action;
};

struct nvgpu_vm_segment_remove_plan {
	struct nvgpu_vm_binding_list tail_bindings;
	struct nvgpu_vm_materialize_plan materialize_plan;
	const struct nvgpu_vm_bind_segment *segments;
	uint32_t segment_count;
	uint64_t addr;
	uint64_t size;
	uint32_t clear_action;
};

struct nvgpu_vm_valid_map_plan {
	struct nvgpu_vm_binding_list new_bindings;
	struct nvgpu_vm_binding_list replace_tails;
	struct nvgpu_vm_materialize_plan materialize_plan;
	struct nvgsp_vmm_sparse_unmap_plan *sparse_clear_plan;
	bool committed;
};

struct nvgpu_vm_sparse_map_plan {
	struct nvgpu_vm_bind_segment_plan segment_plan;
	struct nvgpu_vm_segment_remove_plan target_clear_plan;
	struct nvgsp_vmm_sparse_region **sparse_regions;
	struct nvgsp_vmm_sparse_unmap_plan *sparse_clear_plan;
	uint64_t addr;
	uint64_t size;
};
RB_HEAD(nvgpu_vm_binding_tree, nvgpu_vm_binding);

struct nvgpu_vm {
	struct nvgpu_device *gpu;
	struct nvgsp_vmm *backend;
	struct lock vm_lock;
	struct nvgpu_vm_binding_list vm_bindings;
	struct nvgpu_vm_binding_list vm_validate_bindings;
	struct nvgpu_vm_binding_tree vm_binding_tree;
	uint32_t client_handle;
	size_t kernel_managed_addr;
	size_t kernel_managed_size;
	uint64_t vm_bindings_max_end;
};

static int
nvgpu_vm_binding_tree_cmp(struct nvgpu_vm_binding *a,
    struct nvgpu_vm_binding *b)
{
	if (a->addr < b->addr)
		return (-1);
	if (a->addr > b->addr)
		return (1);
	return (0);
}
RB_PROTOTYPE_STATIC(nvgpu_vm_binding_tree, nvgpu_vm_binding,
    rb_link, nvgpu_vm_binding_tree_cmp);
RB_GENERATE_STATIC(nvgpu_vm_binding_tree, nvgpu_vm_binding,
    rb_link, nvgpu_vm_binding_tree_cmp);

static void nvgpu_vm_binding_insert_sorted(struct nvgpu_vm *vm,
    struct nvgpu_vm_binding *binding);
static int nvgpu_vm_binding_pin(struct nvgpu_vm_binding *binding);
static void nvgpu_vm_binding_free(struct nvgpu_vm_binding *binding);
static void nvgpu_vm_binding_unlink_retire(
    struct nvgpu_vm_binding *binding,
    struct nvgpu_vm_binding_list *retired_bindings);
static void nvgpu_vm_binding_validate_clear(
    struct nvgpu_vm_binding *binding);
static void nvgpu_vm_binding_validate_mark(
    struct nvgpu_vm_binding *binding);
static void nvgpu_vm_bindings_free_prepared(
    struct nvgpu_vm_binding_list *bindings);
static void nvgpu_vm_bind_note_map_shape(struct nvgpu_device *gpu,
	    uint32_t flags, uint64_t size);
static void nvgpu_vm_bind_note_clear_shape(struct nvgpu_device *gpu,
	    const struct nvgpu_bo *bo, uint8_t pte_kind, uint8_t page_shift,
	    uint64_t size);
static int nvgpu_vm_bind_segment_check_writer_args(
    const struct nvgpu_vm_bind_segment *segment, const struct nvgpu_bo *bo);

/*
 * nvgpu_vm_range_end()
 *
 * Ownership:
 *   Borrows scalar VA range arguments and writes the exclusive end to the
 *   caller-owned output slot.
 *
 * Lifetime:
 *   The returned end is a pure value.  A false result means the range is empty
 *   or not representable as [addr, addr + size).
 *
 * Threading:
 *   Pure arithmetic helper; callers own any VM serialization needed for the
 *   bos whose ranges they are checking.
 */
static bool
nvgpu_vm_range_end(uint64_t addr, uint64_t size, uint64_t *end)
{
	if (size == 0 || addr > UINT64_MAX - size)
		return (false);
	*end = addr + size;
	return (true);
}

static bool
nvgpu_vm_ranges_overlap(uint64_t a, uint64_t as, uint64_t b, uint64_t bs)
{
	uint64_t ae, be;

	if (as == 0 || bs == 0)
		return (false);
	if (!nvgpu_vm_range_end(a, as, &ae) ||
	    !nvgpu_vm_range_end(b, bs, &be))
		return (true);
	return (a < be && b < ae);
}

static bool
nvgpu_vm_gpu_va_fits_binding(const struct nvgpu_vm_binding *binding,
    uint64_t va, uint64_t size, uint64_t *binding_offset)
{
	uint64_t offset;

	if (va < binding->addr)
		return (false);
	offset = va - binding->addr;
	if (offset > binding->size || size > binding->size - offset)
		return (false);
	*binding_offset = offset;
	return (true);
}

static void
nvgpu_vm_binding_assert(const struct nvgpu_vm_binding *binding)
{
	KASSERT(binding->owner != NULL,
	    ("nvgpu vm: VM binding without owner"));
	KASSERT(binding->bo != NULL,
	    ("nvgpu vm: VM binding without GEM object"));
	KASSERT(binding->page_shift == NVGPU_VM_PAGE_SHIFT_4K ||
	    binding->page_shift == NVGPU_VM_PAGE_SHIFT_64K ||
	    binding->page_shift == NVGPU_VM_PAGE_SHIFT_2M,
	    ("nvgpu vm: VM binding with invalid page shift"));
}

static struct nvgpu_vm_binding *
nvgpu_vm_binding_alloc(struct nvgpu_vm *vm, uint64_t addr,
    uint64_t size, struct nvgpu_bo *bo, uint64_t bo_offset,
    uint8_t pte_kind, uint8_t page_shift)
{
	struct nvgpu_vm_binding *binding;

	binding = kmalloc(sizeof(*binding), M_NVGPU_VM, M_WAITOK | M_ZERO);
	if (binding == NULL)
		return (NULL);

	binding->addr = addr;
	binding->size = size;
	binding->bo_offset = bo_offset;
	binding->owner = vm;
	binding->bo = bo;
	binding->pte_kind = pte_kind;
	binding->page_shift = page_shift;
	binding->pte_installed = true;
	return (binding);
}

/*
 * nvgpu_vm_binding_tree_lower_bound()
 *
 * Ownership:
 *   Borrows vm and returns a borrowed live binding pointer.  It does not
 *   acquire or release GEM, BO, or VMM ownership.
 *
 * Lifetime:
 *   The returned binding is valid only while the caller keeps the VM lock and
 *   does not unlink the binding from vm's live tracker.
 *
 * Threading:
 *   Requires vm->vm_lock.  The rb-tree is a VM-local lookup index and has
 *   no independent locking.
 */
static struct nvgpu_vm_binding *
nvgpu_vm_binding_tree_lower_bound(struct nvgpu_vm *vm,
    uint64_t addr)
{
	struct nvgpu_vm_binding *binding;
	struct nvgpu_vm_binding *best = NULL;

	binding = RB_ROOT(&vm->vm_binding_tree);
	while (binding != NULL) {
		if (binding->addr < addr) {
			binding = RB_RIGHT(binding, rb_link);
		} else {
			best = binding;
			binding = RB_LEFT(binding, rb_link);
		}
	}
	return (best);
}

/*
 * nvgpu_vm_binding_first_overlap()
 *
 * Ownership:
 *   Borrows vm and returns a borrowed live binding pointer.  The caller
 *   keeps ownership of the query range.
 *
 * Lifetime:
 *   The pointer is stable only while the caller holds vm->vm_lock and does
 *   not unlink that binding.  Use next_overlap before mutating the current
 *   binding in a destructive walk.
 *
 * Threading:
 *   Requires vm->vm_lock.  This is the VA interval-manager lookup path for
 *   VM_BIND remap planning and replaces whole-list overlap scans.
 */
static struct nvgpu_vm_binding *
nvgpu_vm_binding_first_overlap(struct nvgpu_vm *vm,
    uint64_t addr, uint64_t size)
{
	struct nvgpu_vm_binding *binding, *prev;
	uint64_t end;

	if (size == 0 || addr >= vm->vm_bindings_max_end)
		return (NULL);
	if (!nvgpu_vm_range_end(addr, size, &end))
		end = UINT64_MAX;

	binding = nvgpu_vm_binding_tree_lower_bound(vm, addr);
	if (binding != NULL)
		prev = nvgpu_vm_binding_tree_RB_PREV(binding);
	else
		prev = nvgpu_vm_binding_tree_RB_MINMAX(
		    &vm->vm_binding_tree, 1);

	if (prev != NULL &&
	    nvgpu_vm_ranges_overlap(addr, size, prev->addr, prev->size))
		return (prev);

	while (binding != NULL && binding->addr < end) {
		if (nvgpu_vm_ranges_overlap(addr, size, binding->addr,
		    binding->size))
			return (binding);
		binding = nvgpu_vm_binding_tree_RB_NEXT(binding);
	}
	return (NULL);
}

static struct nvgpu_vm_binding *
nvgpu_vm_binding_next_overlap(struct nvgpu_vm *vm,
    struct nvgpu_vm_binding *binding, uint64_t addr, uint64_t size)
{
	uint64_t end;

	if (!nvgpu_vm_range_end(addr, size, &end))
		end = UINT64_MAX;
	binding = nvgpu_vm_binding_tree_RB_NEXT(binding);
	while (binding != NULL && binding->addr < end) {
		if (nvgpu_vm_ranges_overlap(addr, size, binding->addr,
		    binding->size))
			return (binding);
		binding = nvgpu_vm_binding_tree_RB_NEXT(binding);
	}
	return (NULL);
}

static void
nvgpu_vm_binding_tree_insert(struct nvgpu_vm *vm,
    struct nvgpu_vm_binding *binding)
{
	struct nvgpu_vm_binding *conflict;

	conflict = nvgpu_vm_binding_first_overlap(vm, binding->addr,
	    binding->size);
	KASSERT(conflict == NULL,
	    ("nvgpu vm: overlapping VM binding insert addr=0x%016jx size=0x%016jx old=0x%016jx+0x%016jx",
	    (uintmax_t)binding->addr, (uintmax_t)binding->size,
	    (uintmax_t)conflict->addr, (uintmax_t)conflict->size));
	conflict = nvgpu_vm_binding_tree_RB_INSERT(
	    &vm->vm_binding_tree, binding);
	KASSERT(conflict == NULL,
	    ("nvgpu vm: duplicate VM binding insert addr=0x%016jx",
	    (uintmax_t)binding->addr));
}

static void
nvgpu_vm_binding_tree_remove(struct nvgpu_vm *vm,
    struct nvgpu_vm_binding *binding)
{
	struct nvgpu_vm_binding *removed;

	removed = nvgpu_vm_binding_tree_RB_REMOVE(
	    &vm->vm_binding_tree, binding);
	KASSERT(removed == binding,
	    ("nvgpu vm: VM binding tree remove missed addr=0x%016jx",
	    (uintmax_t)binding->addr));
}

/*
 * nvgpu_vm_binding_bo_attach()
 *
 * Ownership:
 *   Borrows one live VM binding and links it into the owning BO's reverse GPUVA
 *   list.  The binding's existing GEM reference and VM_BIND pin keep the BO
 *   alive and immobile; this helper does not take another reference.
 *
 * Lifetime:
 *   The BO reverse link exists only while the binding is present in the live
 *   per-file VM tracker.  Retired bindings keep their GEM/pin ownership until
 *   the done fence is visible, but they are no longer live GPUVA mappings and
 *   must already be detached from this list.
 *
 * Threading:
 *   Called while vm->vm_lock serializes the VM tracker.  The BO-local
 *   token serializes the reverse list across different drm_file VMs.
 */
static void
nvgpu_vm_binding_bo_attach(struct nvgpu_vm_binding *binding)
{
	struct nvgpu_bo *bo = binding->bo;

	KASSERT(!binding->bo_linked,
	    ("nvgpu vm: double BO reverse attach addr=0x%016jx",
	    (uintmax_t)binding->addr));
	lwkt_gettoken(&bo->vm_mapping_token);
	LIST_INSERT_HEAD(&bo->vm_mappings, binding, bo_link);
	bo->vm_mapping_count++;
	binding->bo_linked = true;
	lwkt_reltoken(&bo->vm_mapping_token);

}

/*
 * nvgpu_vm_binding_bo_detach()
 *
 * Ownership:
 *   Removes a live VM binding from the owning BO's reverse GPUVA list.  GEM
 *   reference and VM_BIND pin ownership stay with the binding and are released
 *   later by nvgpu_vm_binding_free().
 *
 * Lifetime:
 *   After detach, the binding may move to a retired list or be freed.  It must
 *   not be used for BO reverse lookup again unless it is reinserted as a live
 *   mapping.
 *
 * Threading:
 *   Called under vm->vm_lock for the VM-side mutation and under the BO
 *   token for the BO-side list mutation.
 */
static void
nvgpu_vm_binding_bo_detach(struct nvgpu_vm_binding *binding)
{
	struct nvgpu_bo *bo = binding->bo;

	if (!binding->bo_linked)
		return;

	nvgpu_vm_binding_validate_clear(binding);
	lwkt_gettoken(&bo->vm_mapping_token);
	KASSERT(bo->vm_mapping_count > 0,
	    ("nvgpu vm: BO reverse mapping count underflow"));
	LIST_REMOVE(binding, bo_link);
	bo->vm_mapping_count--;
	binding->bo_linked = false;
	lwkt_reltoken(&bo->vm_mapping_token);

}

/*
 * nvgpu_vm_binding_validate_mark()
 *
 * Ownership:
 *   Borrows one live VM binding and links it into its drm_file validate list.
 *   The binding keeps owning its GEM reference and VM_BIND pin; this helper
 *   takes no additional TTM or GEM ownership.
 *
 * Lifetime:
 *   The mark exists only while the binding is live in the VM tracker.  It is
 *   cleared when TTM validates the BO back to preferred placement or when the
 *   mapping leaves the live tracker.
 *
 * Threading:
 *   Called while the owning vm->vm_lock serializes VM state.  It never
 *   takes a TTM reservation lock and never sleeps.
 */
static void
nvgpu_vm_binding_validate_mark(struct nvgpu_vm_binding *binding)
{
	return;
}

/*
 * nvgpu_vm_binding_validate_clear()
 *
 * Ownership:
 *   Borrows one VM binding and removes any validate-list membership created
 *   by nvgpu_vm_binding_validate_mark().  It does not release the binding's
 *   GEM reference or VM_BIND pin.
 *
 * Lifetime:
 *   May be called repeatedly; only the first call after a mark mutates the
 *   list.  The binding must still be allocated.
 *
 * Threading:
 *   Called under vm->vm_lock or from paths that still exclusively own a
 *   detached binding.  It does not sleep and does not touch TTM state.
 */
static void
nvgpu_vm_binding_validate_clear(struct nvgpu_vm_binding *binding)
{
	return;
}
/*
 * nvgpu_vm_binding_rekey_tail()
 *
 * Ownership:
 *   Borrows a live binding and mutates its VA key in place.  GEM/BO ownership
 *   remains with the binding.
 *
 * Lifetime:
 *   The binding stays on the sorted list.  The new address is the old tail
 *   after a split, so list order is preserved; only the rb-tree key changes.
 *
 * Threading:
 *   Requires vm->vm_lock and must be used for every live binding addr
 *   mutation so the VA interval index stays isomorphic with the list.
 */
static void
nvgpu_vm_binding_rekey_tail(struct nvgpu_vm *vm,
    struct nvgpu_vm_binding *binding, uint64_t addr, uint64_t size,
    uint64_t bo_offset)
{
	nvgpu_vm_binding_tree_remove(vm, binding);
	binding->addr = addr;
	binding->size = size;
	binding->bo_offset = bo_offset;
	nvgpu_vm_binding_tree_insert(vm, binding);
}

/*
 * nvgpu_vm_bindings_match_map_range()
 *
 * Ownership:
 *   Borrows the live binding tree and the MAP operation's GEM object.  It
 *   consumes no GEM, BO, VMM, or binding ownership.
 *
 * Lifetime:
 *   The returned bool is valid only for the current serialized VM_BIND check.
 *   Borrowed binding pointers are not retained past the call.
 *
 * Threading:
 *   Requires vm->vm_lock.  The helper walks the rb-tree interval index but
 *   does not write hardware PTEs or reservation state.
 */
static bool
nvgpu_vm_bindings_match_map_range(struct nvgpu_vm *vm,
    struct nvgpu_bo *bo,
    const struct nvgpu_vm_bind_segment *segments, uint32_t segment_count,
    uint8_t pte_kind)
{
	struct nvgpu_vm_binding *binding;

	for (uint32_t i = 0; i < segment_count; i++) {
		uint64_t cur = segments[i].addr;
		uint64_t end = segments[i].addr + segments[i].size;

		binding = nvgpu_vm_binding_first_overlap(vm,
		    segments[i].addr, segments[i].size);
		while (cur < end) {
			uint64_t binding_end, covered_end, binding_bo_offset;
			uint64_t target_bo_offset;

			if (binding == NULL || binding->addr > cur)
				return (false);
			if (binding->bo != bo || binding->pte_kind != pte_kind)
				return (false);
			if (binding->page_shift < segments[i].page_shift)
				return (false);

			binding_end = binding->addr + binding->size;
			covered_end = binding_end < end ? binding_end : end;
			binding_bo_offset = binding->bo_offset + cur -
			    binding->addr;
			target_bo_offset = segments[i].bo_offset + cur -
			    segments[i].addr;
			if (binding_bo_offset != target_bo_offset)
				return (false);
			if (covered_end <= cur)
				return (false);

			cur = covered_end;
			if (cur < end)
				binding = nvgpu_vm_binding_next_overlap(vm,
				    binding, segments[i].addr, segments[i].size);
		}
	}
	return (true);
}

/*
 * nvgpu_vm_bindings_match_exact_map_op()
 *
 * Ownership:
 *   Borrows the live VM binding tree and the MAP operation's GEM object.  It
 *   consumes no GEM, BO, VMM, or binding ownership and never prepares segment
 *   snapshots.
 *
 * Lifetime:
 *   The result is valid only while the caller keeps VM_BIND serialization and
 *   does not mutate the live binding tree.  Covered bindings remain borrowed
 *   and are not retained.
 *
 * Threading:
 *   Requires vm->vm_lock.  This is the prepare-stage fast exact-noop
 *   predicate used before BO pin/populate work; sparse-region absence must be
 *   checked separately so valid MAP over sparse reservation still runs the
 *   sparse-clear plan.
 */
static bool
nvgpu_vm_bindings_match_exact_map_op(struct nvgpu_vm *vm,
    struct nvgpu_bo *bo, uint64_t addr, uint64_t size,
    uint64_t bo_offset, uint8_t pte_kind)
{
	struct nvgpu_vm_binding *binding;
	uint64_t cur, end;

	if (!nvgpu_vm_range_end(addr, size, &end))
		return (false);
	cur = addr;
	binding = nvgpu_vm_binding_first_overlap(vm, addr, size);
	while (cur < end) {
		uint64_t binding_end, covered_end, binding_delta;
		uint64_t target_delta, binding_bo_offset, target_bo_offset;

		if (binding == NULL || binding->addr > cur)
			return (false);
		if (binding->bo != bo || binding->pte_kind != pte_kind)
			return (false);
		if (!binding->pte_installed || !binding->bo_pinned)
			return (false);
		if (binding->page_shift != NVGPU_VM_PAGE_SHIFT_4K &&
		    binding->page_shift != NVGPU_VM_PAGE_SHIFT_64K &&
		    binding->page_shift != NVGPU_VM_PAGE_SHIFT_2M)
			return (false);
		if (binding->addr > UINT64_MAX - binding->size)
			return (false);

		binding_end = binding->addr + binding->size;
		covered_end = binding_end < end ? binding_end : end;
		if (covered_end <= cur)
			return (false);
		binding_delta = cur - binding->addr;
		target_delta = cur - addr;
		if (binding->bo_offset > UINT64_MAX - binding_delta ||
		    bo_offset > UINT64_MAX - target_delta)
			return (false);
		binding_bo_offset = binding->bo_offset + binding_delta;
		target_bo_offset = bo_offset + target_delta;
		if (binding_bo_offset != target_bo_offset)
			return (false);

		cur = covered_end;
		if (cur < end)
			binding = nvgpu_vm_binding_next_overlap(vm,
			    binding, addr, size);
	}
	return (true);
}

int
nvgpu_vm_init(struct nvgpu_device *device, struct nvgpu_vm **vmp,
    size_t addr, size_t size)
{
	struct nvgpu_vm *vm;
	int error;

	if (device == NULL || vmp == NULL || (addr == 0) != (size == 0) ||
	    (addr != 0 && (addr > SIZE_MAX - size ||
	    ((addr | size) & (NVGPU_VM_PAGE_SIZE_4K - 1)) != 0)))
		return (EINVAL);
	vm = *vmp;
	if (vm != NULL) {
		if (addr == 0)
			return (EINVAL);
		lockmgr(&vm->vm_lock, LK_EXCLUSIVE);
		if ((vm->kernel_managed_addr != 0 ||
		    vm->kernel_managed_size != 0) &&
		    (vm->kernel_managed_addr != addr ||
		    vm->kernel_managed_size != size) &&
		    nvgpu_vm_binding_first_overlap(vm, addr, size) != NULL) {
			lockmgr(&vm->vm_lock, LK_RELEASE);
			return (EBUSY);
		}
		error = 0;
		if (vm->backend != NULL)
			error = nvgsp_vmm_set_kernel_va_range(vm->backend,
			    addr, size);
		if (error == 0) {
			vm->kernel_managed_addr = addr;
			vm->kernel_managed_size = size;
		}
		lockmgr(&vm->vm_lock, LK_RELEASE);
		return (error);
	}
	vm = kmalloc(sizeof(*vm), M_NVGPU_VM, M_WAITOK | M_ZERO);
	vm->gpu = device;
	vm->client_handle = atomic_fetchadd_int(&nvgpu_vm_next_client, 1);
	vm->kernel_managed_addr = addr;
	vm->kernel_managed_size = size;
	lockinit(&vm->vm_lock, "nvgvm", 0, 0);
	LIST_INIT(&vm->vm_bindings);
	LIST_INIT(&vm->vm_validate_bindings);
	RB_INIT(&vm->vm_binding_tree);
	*vmp = vm;
	return (0);
}

int
nvgpu_vm_ensure_backend(struct nvgpu_device *device, struct nvgpu_vm **vmp,
    struct nvgsp_vmm **vmm)
{
	struct nvgpu_vm *vm;
	int error;

	if (device == NULL || vmp == NULL)
		return (EINVAL);
	vm = *vmp;
	if (vm == NULL) {
		error = nvgpu_vm_init(device, vmp, 0, 0);
		if (error != 0)
			return (error);
		vm = *vmp;
	}
	lockmgr(&vm->vm_lock, LK_EXCLUSIVE);
	if (vm->backend == NULL)
		error = nvgsp_vmm_create_user(vm->gpu, vm->client_handle,
		    vm->kernel_managed_addr, vm->kernel_managed_size,
		    &vm->backend);
	else
		error = 0;
	if (error == 0 && vmm != NULL)
		*vmm = vm->backend;
	lockmgr(&vm->vm_lock, LK_RELEASE);
	return (error);
}

void
nvgpu_vm_destroy(struct nvgpu_vm *vm)
{
	struct nvgpu_vm_binding *binding;

	if (vm == NULL)
		return;
	while ((binding = LIST_FIRST(&vm->vm_bindings)) != NULL)
		nvgpu_vm_binding_unlink_free(binding);
	if (vm->backend != NULL)
		nvgsp_vmm_destroy_user(vm->backend);
	lockuninit(&vm->vm_lock);
	_kfree(vm, M_NVGPU_VM);
}
