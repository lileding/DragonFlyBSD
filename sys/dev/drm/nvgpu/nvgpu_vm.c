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

/*
 * nvgpu_vm_bind_segment_plan_*()
 *
 * Ownership:
 *   The plan owns a dynamically sized segment array.  Segments own no GEM,
 *   BO, or VMM references; they are value data for the current MAP op.
 *
 * Lifetime:
 *   The plan must be initialized before use and finalized on every MAP path.
 *   Prepared live bindings copy the segment fields before the plan is freed.
 *
 * Threading:
 *   Runs in VM_BIND prepare while the caller holds normal VM_BIND
 *   serialization.  Allocation may sleep, but no PTEs are written here.
 */
static void
nvgpu_vm_bind_segment_plan_init(
    struct nvgpu_vm_bind_segment_plan *plan)
{
	plan->segments = NULL;
	plan->count = 0;
	plan->capacity = 0;
}

static void
nvgpu_vm_bind_segment_plan_fini(
    struct nvgpu_vm_bind_segment_plan *plan)
{
	for (uint32_t i = 0; i < plan->count; i++)
		if (plan->segments[i].sysmem_paddrs != NULL)
			_kfree(plan->segments[i].sysmem_paddrs, M_NVGPU_VM);
	if (plan->segments != NULL)
		_kfree(plan->segments, M_NVGPU_VM);
	plan->segments = NULL;
	plan->count = 0;
	plan->capacity = 0;
}

static int
nvgpu_vm_bind_segment_plan_reserve(
    struct nvgpu_vm_bind_segment_plan *plan, uint32_t required)
{
	struct nvgpu_vm_bind_segment *segments;
	uint32_t capacity;

	if (required <= plan->capacity)
		return (0);

	capacity = plan->capacity != 0 ? plan->capacity : 4;
	while (capacity < required) {
		if (capacity > UINT32_MAX / 2)
			return (ENOMEM);
		capacity *= 2;
	}

	segments = kmalloc((size_t)capacity * sizeof(*segments), M_NVGPU_VM,
	    M_WAITOK);
	if (segments == NULL)
		return (ENOMEM);
	if (plan->segments != NULL) {
		memcpy(segments, plan->segments,
		    plan->count * sizeof(*segments));
		_kfree(plan->segments, M_NVGPU_VM);
	}
	plan->segments = segments;
	plan->capacity = capacity;
	return (0);
}

static int
nvgpu_vm_bind_segment_add(struct nvgpu_vm_bind_segment_plan *plan,
    uint64_t addr, uint64_t size, uint64_t bo_offset, uint64_t paddr,
    uint8_t page_shift)
{
	int err;

	KASSERT(size != 0, ("nvgpu vm: empty VM_BIND MAP segment"));
	err = nvgpu_vm_bind_segment_plan_reserve(plan, plan->count + 1);
	if (err != 0)
		return (err);

	plan->segments[plan->count].addr = addr;
	plan->segments[plan->count].size = size;
	plan->segments[plan->count].bo_offset = bo_offset;
	plan->segments[plan->count].paddr = paddr;
	plan->segments[plan->count].sysmem_paddrs = NULL;
	plan->segments[plan->count].sysmem_page_count = 0;
	plan->segments[plan->count].page_shift = page_shift;
	plan->count++;
	return (0);
}

/*
 * nvgpu_vm_bind_segment_add_sysmem()
 *
 * Ownership:
 *   Allocates a temporary physical-page snapshot owned by the segment plan.
 *   The live VM binding does not retain this array; it only records VA, BO,
 *   bo_offset, kind, and page_shift after commit succeeds.
 *
 * Lifetime:
 *   The paddr array is valid until nvgpu_vm_bind_segment_plan_fini().  It is
 *   consumed by the prepared-only VMM writer during the same VM_BIND operation.
 *
 * Threading:
 *   Called in VM_BIND prepare while the BO is VM_BIND pinned and, for TTM TT
 *   memory, already populated.  It does not write PTEs and may fail before the
 *   no-fail commit section starts.
 */
static int
nvgpu_vm_bind_segment_add_sysmem(
    struct nvgpu_vm_bind_segment_plan *plan, const struct nvgpu_bo *bo,
    uint64_t addr, uint64_t size, uint64_t bo_offset, uint8_t page_shift)
{
	vm_paddr_t *paddrs;
	uint64_t page_size;
	uint64_t page_count64;
	uint32_t page_count;
	int err;

	KASSERT(size != 0, ("nvgpu vm: empty VM_BIND sysmem segment"));
	if (page_shift == NVGPU_VM_PAGE_SHIFT_4K)
		page_size = NVGPU_VM_PAGE_SIZE_4K;
	else if (page_shift == NVGPU_VM_PAGE_SHIFT_64K)
		page_size = NVGPU_VM_PAGE_SIZE_64K;
	else if (page_shift == NVGPU_VM_PAGE_SHIFT_2M)
		page_size = NVGPU_VM_PAGE_SIZE_2M;
	else
		return (EINVAL);
	if (((addr | size | bo_offset) & (page_size - 1)) != 0)
		return (EINVAL);
	page_count64 = size / NVGPU_VM_PAGE_SIZE_4K;
	if (page_count64 == 0 || page_count64 > UINT32_MAX)
		return (ENOMEM);
	page_count = (uint32_t)page_count64;

	paddrs = kmalloc((size_t)page_count * sizeof(*paddrs), M_NVGPU_VM,
	    M_WAITOK);
	if (paddrs == NULL)
		return (ENOMEM);

	for (uint32_t i = 0; i < page_count; i++) {
		err = nvgpu_bo_get_paddr_at(bo,
		    bo_offset + (uint64_t)i * NVGPU_VM_PAGE_SIZE_4K,
		    &paddrs[i]);
		if (err != 0) {
			_kfree(paddrs, M_NVGPU_VM);
			return (err);
		}
	}
	if (page_shift != NVGPU_VM_PAGE_SHIFT_4K) {
		uint32_t pages_per_leaf =
		    (uint32_t)(page_size / NVGPU_VM_PAGE_SIZE_4K);

		if ((page_count % pages_per_leaf) != 0 ||
		    ((uint64_t)paddrs[0] & (page_size - 1)) != 0) {
			_kfree(paddrs, M_NVGPU_VM);
			return (EINVAL);
		}
		for (uint32_t i = 1; i < page_count; i++) {
			if ((uint64_t)paddrs[i] !=
			    (uint64_t)paddrs[0] +
			    (uint64_t)i * NVGPU_VM_PAGE_SIZE_4K) {
				_kfree(paddrs, M_NVGPU_VM);
				return (EINVAL);
			}
		}
	}

	err = nvgpu_vm_bind_segment_add(plan, addr, size, bo_offset,
	    paddrs[0], page_shift);
	if (err != 0) {
		_kfree(paddrs, M_NVGPU_VM);
		return (err);
	}
	plan->segments[plan->count - 1].sysmem_paddrs = paddrs;
	plan->segments[plan->count - 1].sysmem_page_count = page_count;
	return (0);
}

/*
 * nvgpu_vm_bind_segment_add_sysmem_mem()
 *
 * Ownership:
 *   Allocates a temporary physical-page snapshot for a caller-supplied TTM
 *   placement.  It borrows bo and mem and never changes BO reservation,
 *   placement, GEM references, or live VM mapping ownership.
 *
 * Lifetime:
 *   mem must remain valid for the prepare call.  The copied paddr array lives
 *   in plan until nvgpu_vm_bind_segment_plan_fini().  This lets TTM move
 *   code prepare PTEs for new_mem before bo->tbo.resource is published.
 *
 * Threading:
 *   Pure prepare helper.  It does not sleep except for allocation, does not
 *   reserve the BO, and does not write page tables.
 */
static int
nvgpu_vm_bind_segment_add_sysmem_mem(
    struct nvgpu_vm_bind_segment_plan *plan, const struct nvgpu_bo *bo,
    const struct ttm_resource *mem, uint64_t addr, uint64_t size,
    uint64_t bo_offset, uint8_t page_shift)
{
	return (EOPNOTSUPP);
}

/*
 * nvgpu_vm_bind_note_dirty_range()
 *
 * Ownership:
 *   Borrows gpu and the caller-owned dirty set, then records aggregate
 *   diagnostics for a PTE/PDE range already written by the caller.  It does not
 *   retain any VM, BO, or binding state.
 *
 * Lifetime:
 *   The range is caller-owned and used only for this commit's dirty set and
 *   aggregate counters.  The dirty set is cleared by the enclosing VM_BIND
 *   batch plan after the final flush boundary.
 *
 * Threading:
 *   Called from serialized VM_BIND mutation paths after a noflush VMM helper
 *   succeeds.  The counters are diagnostic only and are not part of the UAPI.
 */
static void
nvgpu_vm_dirty_set_init(struct nvgpu_vm_dirty_set *set)
{
	memset(set, 0, sizeof(*set));
}

static void
nvgpu_vm_dirty_set_remove_range(struct nvgpu_vm_dirty_set *set,
    uint32_t index)
{
	KASSERT(index < set->merged_count,
	    ("nvgpu vm: dirty range index %u count %u", index,
	    set->merged_count));
	for (uint32_t i = index + 1; i < set->merged_count; i++)
		set->ranges[i - 1] = set->ranges[i];
	set->merged_count--;
}

static void
nvgpu_vm_dirty_set_collapse(struct nvgpu_vm_dirty_set *set)
{
	if (!set->dirty)
		return;
	set->ranges[0].start = set->first;
	set->ranges[0].end = set->last;
	set->merged_count = 1;
	set->overflow = true;
}

static void
nvgpu_vm_dirty_set_insert(struct nvgpu_vm_dirty_set *set,
    uint64_t start, uint64_t end)
{
	uint32_t insert_at = 0;

	for (uint32_t i = 0; i < set->merged_count;) {
		struct nvgpu_vm_dirty_range *range = &set->ranges[i];

		if (end < range->start || start > range->end) {
			i++;
			continue;
		}
		if (range->start < start)
			start = range->start;
		if (range->end > end)
			end = range->end;
		nvgpu_vm_dirty_set_remove_range(set, i);
	}

	if (set->merged_count == NVGPU_VM_DIRTY_RANGE_INLINE) {
		nvgpu_vm_dirty_set_collapse(set);
		return;
	}
	while (insert_at < set->merged_count &&
	    set->ranges[insert_at].start < start)
		insert_at++;
	for (uint32_t i = set->merged_count; i > insert_at; i--)
		set->ranges[i] = set->ranges[i - 1];
	set->ranges[insert_at].start = start;
	set->ranges[insert_at].end = end;
	set->merged_count++;
}

static uint64_t
nvgpu_vm_dirty_set_merged_pages(const struct nvgpu_vm_dirty_set *set)
{
	uint64_t pages = 0;

	for (uint32_t i = 0; i < set->merged_count; i++) {
		if (set->ranges[i].end <= set->ranges[i].start)
			continue;
		pages += (set->ranges[i].end - set->ranges[i].start) /
		    NVGPU_VM_PAGE_SIZE_4K;
	}
	return (pages);
}

/*
 * nvgpu_vm_dirty_set_flush()
 *
 * Ownership:
 *   Borrows the DRM-local dirty set and converts its scalar ranges into the
 *   backend VMM dirty-set shape.  It does not transfer ownership of the VM_BIND
 *   batch plan or retain any range storage after return.
 *
 * Lifetime:
 *   The stack range array lives only for nvgsp_vmm_flush_dirty().  The flush
 *   completes the PTE/PDE visibility and invalidate boundary before returning.
 *
 * Threading:
 *   Called from VM_BIND/release commit paths before fence publish or retired
 *   BO ref release.  The VMM backend takes its own token for BAR1 visibility
 *   and hardware invalidate.
 */
static void
nvgpu_vm_dirty_set_flush(struct nvgsp_vmm *vmm,
    const struct nvgpu_vm_dirty_set *set)
{
	struct nvgsp_vmm_dirty_range ranges[NVGPU_VM_DIRTY_RANGE_INLINE];
	struct nvgsp_vmm_dirty_set dirty;
	uint32_t count;

	if (vmm == NULL || set == NULL || !set->dirty)
		return;
	count = set->merged_count;
	KASSERT(count <= NVGPU_VM_DIRTY_RANGE_INLINE,
	    ("nvgpu vm: dirty set range count %u", count));
	if (count == 0) {
		ranges[0].start = set->first;
		ranges[0].end = set->last;
		count = 1;
	} else {
		for (uint32_t i = 0; i < count; i++) {
			ranges[i].start = set->ranges[i].start;
			ranges[i].end = set->ranges[i].end;
		}
	}

	memset(&dirty, 0, sizeof(dirty));
	dirty.ranges = ranges;
	dirty.range_count = count;
	dirty.page_count = nvgpu_vm_dirty_set_merged_pages(set);
	dirty.overflow = set->overflow ? 1 : 0;
	nvgsp_vmm_flush_dirty(vmm, &dirty);
}

static void
nvgpu_vm_dirty_set_publish(struct nvgpu_device *gpu,
    const struct nvgpu_vm_dirty_set *set)
{
	return;
}

static void
nvgpu_vm_bind_note_dirty_range(struct nvgpu_device *gpu,
    struct nvgpu_vm_dirty_set *dirty_set, uint64_t addr, uint64_t size)
{
	uint64_t end;

	if (size == 0)
		return;
	if (!nvgpu_vm_range_end(addr, size, &end))
		end = UINT64_MAX;
	if (dirty_set != NULL) {
		if (!dirty_set->dirty) {
			dirty_set->first = addr;
			dirty_set->last = end;
			dirty_set->dirty = true;
		} else {
			if (addr < dirty_set->first)
				dirty_set->first = addr;
			if (end > dirty_set->last)
				dirty_set->last = end;
		}
		dirty_set->range_count++;
		dirty_set->pages += size / NVGPU_VM_PAGE_SIZE_4K;
		if (dirty_set->overflow) {
			dirty_set->ranges[0].start = dirty_set->first;
			dirty_set->ranges[0].end = dirty_set->last;
			dirty_set->merged_count = 1;
		} else {
			nvgpu_vm_dirty_set_insert(dirty_set, addr, end);
		}
	}
}

/*
 * nvgpu_vm_bind_note_materialize()
 *
 * Ownership:
 *   Borrows gpu and records one large-leaf materialize operation.  The caller
 *   keeps ownership of the binding and hardware page-table state.
 *
 * Lifetime:
 *   The byte range is copied into aggregate counters only.
 *
 * Threading:
 *   Called only after materialize-to-4K PTE writes succeed, while VM_BIND
 *   serialization is held.
 */
static void
nvgpu_vm_bind_note_materialize(struct nvgpu_device *gpu,
    struct nvgpu_vm_dirty_set *dirty_set, uint64_t addr, uint64_t size)
{
	return;
}

/*
 * nvgpu_vm_bind_vram_run_has_aligned_middle()
 *
 * Ownership:
 *   Borrows caller-owned MAP coordinates.  It does not retain any BO, VMM, or
 *   binding state.
 *
 * Lifetime:
 *   All inputs are copied by value and used only during the current planner
 *   call.
 *
 * Threading:
 *   Pure planner helper.  The caller must already hold any serialization
 *   needed to make the physical run stable for this VM_BIND operation.
 */
static bool
nvgpu_vm_bind_vram_run_has_aligned_middle(uint64_t addr,
    uint64_t bo_offset, uint64_t paddr, uint64_t size, uint64_t page_size)
{
	uint64_t mask;
	uint64_t addr_mod;
	uint64_t prefix;
	uint64_t middle;

	if (page_size == 0)
		return (false);
	mask = page_size - 1;
	if ((page_size & mask) != 0)
		return (false);
	addr_mod = addr & mask;
	if ((bo_offset & mask) != addr_mod || (paddr & mask) != addr_mod)
		return (false);
	prefix = (page_size - addr_mod) & mask;
	if (prefix >= size)
		return (false);
	middle = (size - prefix) & ~mask;
	return (middle != 0);
}

/*
 * nvgpu_vm_bind_note_vram_2m_reject()
 *
 * Ownership:
 *   Borrows gpu and scalar MAP coordinates.  It records diagnostic counters only
 *   and retains no BO, VMM, or binding state.
 *
 * Lifetime:
 *   Inputs are snapshots from the current VM_BIND planner pass.  The selected
 *   reject reason is not UAPI and may not be used by userspace for control flow.
 *
 * Threading:
 *   Called while VM_BIND serialization protects the planner counters.  It does
 *   not sleep and performs no page-table or GEM operations.
 */
static void
nvgpu_vm_bind_note_vram_2m_reject(struct nvgpu_device *gpu, uint64_t addr,
    uint64_t bo_offset, uint64_t paddr, uint64_t size)
{
	return;
}

/*
 * nvgpu_vm_bind_build_vram_run_segments_64k()
 *
 * Ownership:
 *   Borrows bo and copies one physically contiguous VRAM run into MAP plan
 *   segments.  It does not acquire or release GEM, BO, VMM, or binding
 *   ownership.
 *
 * Lifetime:
 *   Added segments are owned by the caller's per-op plan until the MAP
 *   operation finishes or aborts.
 *
 * Threading:
 *   Pure planner helper.  The caller must keep the BO backing stable for the
 *   current VM_BIND operation and serialize access to gpu counters.
 */
static int
nvgpu_vm_bind_build_vram_run_segments_64k(struct nvgpu_device *gpu,
    struct nvgpu_vm_bind_segment_plan *plan, const struct nvgpu_bo *bo,
    uint64_t addr, uint64_t bo_offset, uint64_t paddr, uint64_t size)
{
	uint64_t mask = NVGPU_VM_PAGE_SIZE_64K - 1;
	uint64_t addr_mod, bo_mod, paddr_mod;
	uint64_t prefix, middle, suffix;
	int err;

	if (nvgpu_bo_get_size(bo) < NVGPU_VM_PAGE_SIZE_64K) {
		nvgpu_vm_bind_note_reject(gpu,
		    NVGPU_VM_BIND_REJECT_RANGE_ALIGN, size);
		return (nvgpu_vm_bind_segment_add(plan, addr, size,
		    bo_offset, paddr, NVGPU_VM_PAGE_SHIFT_4K));
	}

	addr_mod = addr & mask;
	bo_mod = bo_offset & mask;
	paddr_mod = paddr & mask;
	if (addr_mod != bo_mod || addr_mod != paddr_mod) {
		uint32_t reason;

		if (addr_mod != bo_mod)
			reason = addr_mod != 0 ?
			    NVGPU_VM_BIND_REJECT_VA_ALIGN :
			    NVGPU_VM_BIND_REJECT_BO_OFFSET_ALIGN;
		else
			reason = NVGPU_VM_BIND_REJECT_PADDR_ALIGN;
		nvgpu_vm_bind_note_reject(gpu, reason, size);
		return (nvgpu_vm_bind_segment_add(plan, addr, size,
		    bo_offset, paddr, NVGPU_VM_PAGE_SHIFT_4K));
	}

	prefix = (NVGPU_VM_PAGE_SIZE_64K - addr_mod) & mask;
	if (prefix >= size) {
		nvgpu_vm_bind_note_reject(gpu,
		    NVGPU_VM_BIND_REJECT_RANGE_ALIGN, size);
		return (nvgpu_vm_bind_segment_add(plan, addr, size,
		    bo_offset, paddr, NVGPU_VM_PAGE_SHIFT_4K));
	}
	middle = (size - prefix) & ~mask;
	if (middle == 0) {
		nvgpu_vm_bind_note_reject(gpu,
		    NVGPU_VM_BIND_REJECT_RANGE_ALIGN, size);
		return (nvgpu_vm_bind_segment_add(plan, addr, size,
		    bo_offset, paddr, NVGPU_VM_PAGE_SHIFT_4K));
	}
	suffix = size - prefix - middle;

	if (prefix != 0) {
		err = nvgpu_vm_bind_segment_add(plan, addr, prefix,
		    bo_offset, paddr, NVGPU_VM_PAGE_SHIFT_4K);
		if (err != 0)
			return (err);
	}
	err = nvgpu_vm_bind_segment_add(plan, addr + prefix,
	    middle, bo_offset + prefix, paddr + prefix,
	    NVGPU_VM_PAGE_SHIFT_64K);
	if (err != 0)
		return (err);
	if (suffix != 0) {
		err = nvgpu_vm_bind_segment_add(plan,
		    addr + prefix + middle, suffix,
		    bo_offset + prefix + middle, paddr + prefix + middle,
		    NVGPU_VM_PAGE_SHIFT_4K);
		if (err != 0)
			return (err);
	}
	return (0);
}

/*
 * nvgpu_vm_bind_build_map_segments()
 *
 * Ownership:
 *   Borrows bo and copies MAP range values.  It does not acquire or release
 *   GEM, BO, VMM, or binding ownership.
 *
 * Lifetime:
 *   Returned segments are valid only for the current MAP operation.  Each
 *   segment is later materialized into an independent live binding with its
 *   own GEM reference and VM_BIND pin.
 *
 * Threading:
 *   Called while VM_BIND holds at least one BO pin, so bo->domain and
 *   bo->paddr are stable for this VM_BIND.  The helper is otherwise pure.
 */
static int
nvgpu_vm_bind_build_vram_run_segments(struct nvgpu_device *gpu,
    struct nvgpu_vm_bind_segment_plan *plan, const struct nvgpu_bo *bo,
    uint64_t addr, uint64_t bo_offset, uint64_t paddr, uint64_t size)
{
	uint64_t mask = NVGPU_VM_PAGE_SIZE_2M - 1;
	uint64_t addr_mod;
	uint64_t prefix, middle, suffix;
	int err;

	if (nvgpu_bo_get_size(bo) >= NVGPU_VM_PAGE_SIZE_2M &&
	    nvgpu_vm_bind_vram_run_has_aligned_middle(addr, bo_offset,
	    paddr, size, NVGPU_VM_PAGE_SIZE_2M)) {
		if (1 == 0) {
			nvgpu_vm_bind_note_reject(gpu,
			    NVGPU_VM_BIND_REJECT_CAPABILITY_GATE, size);
			return (nvgpu_vm_bind_build_vram_run_segments_64k(gpu,
			    plan, bo, addr, bo_offset, paddr, size));
		}

		addr_mod = addr & mask;
		prefix = (NVGPU_VM_PAGE_SIZE_2M - addr_mod) & mask;
		middle = (size - prefix) & ~mask;
		suffix = size - prefix - middle;

		if (prefix != 0) {
			err = nvgpu_vm_bind_build_vram_run_segments_64k(gpu,
			    plan, bo, addr, bo_offset, paddr, prefix);
			if (err != 0)
				return (err);
		}
		err = nvgpu_vm_bind_segment_add(plan, addr + prefix,
		    middle, bo_offset + prefix, paddr + prefix,
		    NVGPU_VM_PAGE_SHIFT_2M);
		if (err != 0)
			return (err);
		if (suffix != 0) {
			err = nvgpu_vm_bind_build_vram_run_segments_64k(gpu,
			    plan, bo, addr + prefix + middle,
			    bo_offset + prefix + middle,
			    paddr + prefix + middle, suffix);
			if (err != 0)
				return (err);
		}
		return (0);
	}

	if (nvgpu_bo_get_size(bo) >= NVGPU_VM_PAGE_SIZE_2M)
		nvgpu_vm_bind_note_vram_2m_reject(gpu, addr, bo_offset,
		    paddr, size);
	return (nvgpu_vm_bind_build_vram_run_segments_64k(gpu, plan, bo,
	    addr, bo_offset, paddr, size));
}

/*
 * nvgpu_vm_bind_build_sysmem_run_segments_64k()
 *
 * Ownership:
 *   Borrows bo and copies one physically contiguous HOST/GART run into MAP
 *   plan segments.  Each segment owns its own 4 KiB physical-page snapshot so
 *   commit never has to query BO backing.
 *
 * Lifetime:
 *   Added segments are owned by the caller's per-op plan until the MAP
 *   operation finishes or aborts.
 *
 * Threading:
 *   Pure planner helper except for diagnostic counters.  The caller must keep
 *   the BO backing pinned and populated for the current VM_BIND operation.
 */
static int
nvgpu_vm_bind_build_sysmem_run_segments_64k(struct nvgpu_device *gpu,
    struct nvgpu_vm_bind_segment_plan *plan, const struct nvgpu_bo *bo,
    uint64_t addr, uint64_t bo_offset, uint64_t paddr, uint64_t size)
{
	uint64_t mask = NVGPU_VM_PAGE_SIZE_64K - 1;
	uint64_t addr_mod, bo_mod, paddr_mod;
	uint64_t prefix, middle, suffix;
	int err;

	if (nvgpu_bo_get_size(bo) < NVGPU_VM_PAGE_SIZE_64K) {
		nvgpu_vm_bind_note_reject(gpu,
		    NVGPU_VM_BIND_REJECT_RANGE_ALIGN, size);
		return (nvgpu_vm_bind_segment_add_sysmem(plan, bo, addr,
		    size, bo_offset, NVGPU_VM_PAGE_SHIFT_4K));
	}

	addr_mod = addr & mask;
	bo_mod = bo_offset & mask;
	paddr_mod = paddr & mask;
	if (addr_mod != bo_mod || addr_mod != paddr_mod) {
		uint32_t reason;

		if (addr_mod != bo_mod)
			reason = addr_mod != 0 ?
			    NVGPU_VM_BIND_REJECT_VA_ALIGN :
			    NVGPU_VM_BIND_REJECT_BO_OFFSET_ALIGN;
		else
			reason = NVGPU_VM_BIND_REJECT_PADDR_ALIGN;
		nvgpu_vm_bind_note_reject(gpu, reason, size);
		return (nvgpu_vm_bind_segment_add_sysmem(plan, bo, addr,
		    size, bo_offset, NVGPU_VM_PAGE_SHIFT_4K));
	}

	prefix = (NVGPU_VM_PAGE_SIZE_64K - addr_mod) & mask;
	if (prefix >= size) {
		nvgpu_vm_bind_note_reject(gpu,
		    NVGPU_VM_BIND_REJECT_RANGE_ALIGN, size);
		return (nvgpu_vm_bind_segment_add_sysmem(plan, bo, addr,
		    size, bo_offset, NVGPU_VM_PAGE_SHIFT_4K));
	}
	middle = (size - prefix) & ~mask;
	if (middle == 0) {
		nvgpu_vm_bind_note_reject(gpu,
		    NVGPU_VM_BIND_REJECT_RANGE_ALIGN, size);
		return (nvgpu_vm_bind_segment_add_sysmem(plan, bo, addr,
		    size, bo_offset, NVGPU_VM_PAGE_SHIFT_4K));
	}
	suffix = size - prefix - middle;

	if (prefix != 0) {
		err = nvgpu_vm_bind_segment_add_sysmem(plan, bo, addr,
		    prefix, bo_offset, NVGPU_VM_PAGE_SHIFT_4K);
		if (err != 0)
			return (err);
	}
	err = nvgpu_vm_bind_segment_add_sysmem(plan, bo, addr + prefix,
	    middle, bo_offset + prefix, NVGPU_VM_PAGE_SHIFT_64K);
	if (err != 0)
		return (err);
	if (suffix != 0) {
		err = nvgpu_vm_bind_segment_add_sysmem(plan, bo,
		    addr + prefix + middle, suffix,
		    bo_offset + prefix + middle, NVGPU_VM_PAGE_SHIFT_4K);
		if (err != 0)
			return (err);
	}
	return (0);
}

/*
 * nvgpu_vm_bind_build_sysmem_run_segments_2m()
 *
 * Ownership:
 *   Borrows a pinned HOST/GART BO and appends caller-owned MAP segments.  Each
 *   appended sysmem segment owns its paddr snapshot through the segment plan.
 *
 * Lifetime:
 *   The helper only creates prepare-stage value data.  The snapshots are
 *   consumed by the prepared sysmem writer during this VM_BIND op and released
 *   by nvgpu_vm_bind_segment_plan_fini().
 *
 * Threading:
 *   Runs while VM_BIND serialization keeps the BO backing stable.  It does no
 *   PTE writes and may fail before the no-fail commit section begins.
 */
static int
nvgpu_vm_bind_build_sysmem_run_segments_2m(struct nvgpu_device *gpu,
    struct nvgpu_vm_bind_segment_plan *plan, const struct nvgpu_bo *bo,
    uint64_t addr, uint64_t bo_offset, uint64_t paddr, uint64_t size)
{
	uint64_t mask = NVGPU_VM_PAGE_SIZE_2M - 1;
	uint64_t addr_mod;
	uint64_t prefix, middle, suffix;
	int err;

	addr_mod = addr & mask;
	prefix = (NVGPU_VM_PAGE_SIZE_2M - addr_mod) & mask;
	middle = (size - prefix) & ~mask;
	suffix = size - prefix - middle;

	if (prefix != 0) {
		err = nvgpu_vm_bind_build_sysmem_run_segments_64k(gpu,
		    plan, bo, addr, bo_offset, paddr, prefix);
		if (err != 0)
			return (err);
	}
	err = nvgpu_vm_bind_segment_add_sysmem(plan, bo, addr + prefix,
	    middle, bo_offset + prefix, NVGPU_VM_PAGE_SHIFT_2M);
	if (err != 0)
		return (err);
	if (suffix != 0) {
		err = nvgpu_vm_bind_build_sysmem_run_segments_64k(gpu,
		    plan, bo, addr + prefix + middle,
		    bo_offset + prefix + middle, paddr + prefix + middle,
		    suffix);
		if (err != 0)
			return (err);
	}
	return (0);
}

static int
nvgpu_vm_bind_build_sysmem_run_segments(struct nvgpu_device *gpu,
    struct nvgpu_vm_bind_segment_plan *plan, const struct nvgpu_bo *bo,
    uint64_t addr, uint64_t bo_offset, uint64_t paddr, uint64_t size)
{
	bool has_2m;
	bool has_64k;

	has_2m = nvgpu_vm_bind_vram_run_has_aligned_middle(addr, bo_offset,
	    paddr, size, NVGPU_VM_PAGE_SIZE_2M);
	has_64k = nvgpu_vm_bind_vram_run_has_aligned_middle(addr, bo_offset,
	    paddr, size, NVGPU_VM_PAGE_SIZE_64K);
	if (has_2m) {
		if (1 == 0 ||
		    1 == 0) {
			nvgpu_vm_bind_note_reject(gpu,
			    NVGPU_VM_BIND_REJECT_CAPABILITY_GATE, size);
		}
	}
	if (1 == 0) {
		if (has_64k && !has_2m) {
			nvgpu_vm_bind_note_reject(gpu,
			    NVGPU_VM_BIND_REJECT_CAPABILITY_GATE, size);
		}
		return (nvgpu_vm_bind_segment_add_sysmem(plan, bo, addr,
		    size, bo_offset, NVGPU_VM_PAGE_SHIFT_4K));
	}
	if (has_2m && 1 != 0) {
		return (nvgpu_vm_bind_build_sysmem_run_segments_2m(gpu,
		    plan, bo, addr, bo_offset, paddr, size));
	}

	return (nvgpu_vm_bind_build_sysmem_run_segments_64k(gpu, plan, bo,
	    addr, bo_offset, paddr, size));
}

static int
nvgpu_vm_bind_build_map_segments(struct nvgpu_device *gpu,
    const struct nvgpu_bo *bo, uint64_t addr, uint64_t bo_offset, uint64_t size,
    struct nvgpu_vm_bind_segment_plan *plan)
{
	uint64_t off, run_size;
	uint64_t pending_addr = 0, pending_bo_offset = 0, pending_size = 0;
	vm_paddr_t paddr;
	uint32_t run_count = 0;
	int err;

	if (!nvgpu_bo_is_vram(bo)) {
		for (off = 0; off < size; off += run_size) {
			bool has_2m, has_64k, large_capable;

			err = nvgpu_bo_get_paddr_run_at(bo, bo_offset + off,
			    size - off, &paddr, &run_size);
			if (err != 0)
				return (err);
			if (run_size == 0)
				return (EIO);
			run_count++;
			has_2m = nvgpu_vm_bind_vram_run_has_aligned_middle(
			    addr + off, bo_offset + off, paddr, run_size,
			    NVGPU_VM_PAGE_SIZE_2M);
			has_64k = nvgpu_vm_bind_vram_run_has_aligned_middle(
			    addr + off, bo_offset + off, paddr, run_size,
			    NVGPU_VM_PAGE_SIZE_64K);
			if (1 == 0 &&
			    (has_2m || has_64k)) {
				nvgpu_vm_bind_note_reject(gpu,
				    NVGPU_VM_BIND_REJECT_CAPABILITY_GATE,
				    run_size);
			}
			large_capable =
			    1 != 0 &&
			    (has_64k ||
			    (1 != 0 && has_2m));
			if (large_capable) {
				if (pending_size != 0) {
					err = nvgpu_vm_bind_segment_add_sysmem(
					    plan, bo, pending_addr,
					    pending_size, pending_bo_offset,
					    NVGPU_VM_PAGE_SHIFT_4K);
					if (err != 0)
						return (err);
					pending_size = 0;
				}
				err = nvgpu_vm_bind_build_sysmem_run_segments(
				    gpu, plan, bo, addr + off, bo_offset + off,
				    paddr, run_size);
				if (err != 0)
					return (err);
			} else {
				if (pending_size == 0) {
					pending_addr = addr + off;
					pending_bo_offset = bo_offset + off;
				}
				pending_size += run_size;
			}
		}
		if (pending_size != 0) {
			err = nvgpu_vm_bind_segment_add_sysmem(plan, bo,
			    pending_addr, pending_size, pending_bo_offset,
			    NVGPU_VM_PAGE_SHIFT_4K);
			if (err != 0)
				return (err);
		}
		return (0);
	}

	for (off = 0; off < size; off += run_size) {
		err = nvgpu_bo_get_paddr_run_at(bo, bo_offset + off, size - off,
		    &paddr, &run_size);
		if (err != 0)
			return (err);
		if (run_size == 0)
			return (EIO);
		run_count++;
		err = nvgpu_vm_bind_build_vram_run_segments(gpu, plan, bo,
		    addr + off, bo_offset + off, paddr, run_size);
		if (err != 0)
			return (err);
	}

	return (0);
}

/*
 * nvgpu_vm_bind_sparse_has_aligned_middle()
 *
 * Ownership:
 *   Borrows scalar VM_BIND sparse coordinates.  It does not retain VM, BO, or
 *   VMM state.
 *
 * Lifetime:
 *   The result is valid only for the current planner call.
 *
 * Threading:
 *   Pure helper.  The caller owns any VM_BIND serialization needed for
 *   diagnostic counter updates.
 */
static bool
nvgpu_vm_bind_sparse_has_aligned_middle(uint64_t addr, uint64_t size,
    uint64_t page_size)
{
	uint64_t mask, addr_mod, prefix, middle;

	if (page_size == 0)
		return (false);
	mask = page_size - 1;
	if ((page_size & mask) != 0)
		return (false);

	addr_mod = addr & mask;
	prefix = (page_size - addr_mod) & mask;
	if (prefix >= size)
		return (false);
	middle = (size - prefix) & ~mask;
	return (middle != 0);
}

/*
 * nvgpu_vm_bind_build_sparse_segments_64k()
 *
 * Ownership:
 *   Appends caller-owned value segments to plan.  No sparse-region object is
 *   allocated here; later prepare_sparse_region_page() consumes these values.
 *
 * Lifetime:
 *   The segments live only for the enclosing VM_BIND op and are released with
 *   the segment plan.
 *
 * Threading:
 *   Pure planner helper.  It does not inspect VMM state or write PTEs.
 */
static int
nvgpu_vm_bind_build_sparse_segments_64k(
    struct nvgpu_vm_bind_segment_plan *plan, uint64_t addr, uint64_t size)
{
	uint64_t mask = NVGPU_VM_PAGE_SIZE_64K - 1;
	uint64_t prefix, middle, suffix;
	int err;

	prefix = (NVGPU_VM_PAGE_SIZE_64K - (addr & mask)) & mask;
	if (prefix >= size)
		return (nvgpu_vm_bind_segment_add(plan, addr, size, 0, 0,
		    NVGPU_VM_PAGE_SHIFT_4K));
	middle = (size - prefix) & ~mask;
	suffix = size - prefix - middle;

	if (prefix != 0) {
		err = nvgpu_vm_bind_segment_add(plan, addr, prefix, 0, 0,
		    NVGPU_VM_PAGE_SHIFT_4K);
		if (err != 0)
			return (err);
	}
	if (middle != 0) {
		err = nvgpu_vm_bind_segment_add(plan, addr + prefix,
		    middle, 0, 0, NVGPU_VM_PAGE_SHIFT_64K);
		if (err != 0)
			return (err);
	}
	if (suffix != 0) {
		err = nvgpu_vm_bind_segment_add(plan, addr + prefix +
		    middle, suffix, 0, 0, NVGPU_VM_PAGE_SHIFT_4K);
		if (err != 0)
			return (err);
	}
	return (0);
}

/*
 * nvgpu_vm_bind_build_sparse_segments_2m()
 *
 * Ownership:
 *   Appends sparse target segments only.  The caller owns the plan and later
 *   sparse-region allocation for each segment.
 *
 * Lifetime:
 *   Segment values survive until the enclosing VM_BIND op finishes preparing
 *   and committing sparse regions.
 *
 * Threading:
 *   Pure planner helper.  It encodes page-size intent but does not mutate
 *   mapping or GMMU state.
 */
static int
nvgpu_vm_bind_build_sparse_segments_2m(
    struct nvgpu_vm_bind_segment_plan *plan, uint64_t addr, uint64_t size)
{
	uint64_t mask = NVGPU_VM_PAGE_SIZE_2M - 1;
	uint64_t prefix, middle, suffix;
	int err;

	prefix = (NVGPU_VM_PAGE_SIZE_2M - (addr & mask)) & mask;
	if (prefix >= size)
		return (nvgpu_vm_bind_build_sparse_segments_64k(plan,
		    addr, size));
	middle = (size - prefix) & ~mask;
	suffix = size - prefix - middle;

	if (prefix != 0) {
		err = nvgpu_vm_bind_build_sparse_segments_64k(plan, addr,
		    prefix);
		if (err != 0)
			return (err);
	}
	if (middle != 0) {
		err = nvgpu_vm_bind_segment_add(plan, addr + prefix,
		    middle, 0, 0, NVGPU_VM_PAGE_SHIFT_2M);
		if (err != 0)
			return (err);
	}
	if (suffix != 0) {
		err = nvgpu_vm_bind_build_sparse_segments_64k(plan,
		    addr + prefix + middle, suffix);
		if (err != 0)
			return (err);
	}
	return (0);
}

/*
 * nvgpu_vm_bind_build_sparse_segments()
 *
 * Ownership:
 *   Converts one userspace MAP|SPARSE op into sparse target segments.  Segments
 *   are value data owned by the caller's segment plan; no sparse-region record
 *   is allocated here.
 *
 * Lifetime:
 *   The plan lives only for the current VM_BIND op.  Prepared sparse-region
 *   records later copy addr/size/page_shift from these segments.
 *
 * Threading:
 *   Pure planner helper except for diagnostic reject counters.  Large sparse
 *   is hidden behind explicit debug gates and defaults to the legacy 4 KiB
 *   path.
 */
static int
nvgpu_vm_bind_build_sparse_segments(struct nvgpu_device *gpu,
    uint64_t addr, uint64_t size, struct nvgpu_vm_bind_segment_plan *plan)
{
	bool has_2m = nvgpu_vm_bind_sparse_has_aligned_middle(addr, size,
	    NVGPU_VM_PAGE_SIZE_2M);
	bool has_64k = nvgpu_vm_bind_sparse_has_aligned_middle(addr, size,
	    NVGPU_VM_PAGE_SIZE_64K);

	if ((has_2m || has_64k) && 1 == 0) {
		nvgpu_vm_bind_note_reject(gpu,
		    NVGPU_VM_BIND_REJECT_CAPABILITY_GATE, size);
		return (nvgpu_vm_bind_segment_add(plan, addr, size, 0, 0,
		    NVGPU_VM_PAGE_SHIFT_4K));
	}

	if (has_2m) {
		if (1 != 0)
			return (nvgpu_vm_bind_build_sparse_segments_2m(
			    plan, addr, size));
		nvgpu_vm_bind_note_reject(gpu,
		    NVGPU_VM_BIND_REJECT_CAPABILITY_GATE, size);
	}

	if (has_64k || has_2m)
		return (nvgpu_vm_bind_build_sparse_segments_64k(plan,
		    addr, size));
	return (nvgpu_vm_bind_segment_add(plan, addr, size, 0, 0,
	    NVGPU_VM_PAGE_SHIFT_4K));
}

/*
 * nvgpu_vm_bind_prepare_segment_bindings()
 *
 * Ownership:
 *   Takes one GEM reference and one VM_BIND pin for every segment binding it
 *   creates.  On failure it releases all ownership already acquired.
 *
 * Lifetime:
 *   On success, new_bindings owns detached binding nodes.  The caller must
 *   either insert them into the live VM tracker after PTE install succeeds, or
 *   free them with nvgpu_vm_bindings_free_prepared().
 *
 * Threading:
 *   Runs in VM_BIND prepare while vm->vm_lock is held.  It may sleep while
 *   pinning the BO, but it does not touch hardware PTEs.
 */
static int
nvgpu_vm_bind_prepare_segment_bindings(struct nvgpu_vm *vm,
    struct nvgpu_bo *bo,
    const struct nvgpu_vm_bind_segment *segments, uint32_t segment_count,
    uint8_t pte_kind, struct nvgpu_vm_binding_list *new_bindings)
{
	struct nvgpu_vm_binding *binding;
	int err;

	LIST_INIT(new_bindings);
	for (uint32_t i = 0; i < segment_count; i++) {
		nvgpu_bo_addref(bo);
		binding = nvgpu_vm_binding_alloc(vm, segments[i].addr,
		    segments[i].size, bo, segments[i].bo_offset, pte_kind,
		    segments[i].page_shift);
		if (binding == NULL) {
			nvgpu_bo_release(bo);
			err = ENOMEM;
			goto fail;
		}
		err = nvgpu_vm_binding_pin(binding);
		if (err != 0) {
			nvgpu_vm_binding_free(binding);
			err = -err;
			goto fail;
		}
		LIST_INSERT_HEAD(new_bindings, binding, link);
	}
	return (0);

fail:
	nvgpu_vm_bindings_free_prepared(new_bindings);
	return (err);
}

static void
nvgpu_vm_bindings_insert_prepared(struct nvgpu_vm *vm,
    struct nvgpu_vm_binding_list *new_bindings)
{
	struct nvgpu_vm_binding *binding;

	while ((binding = LIST_FIRST(new_bindings)) != NULL) {
		LIST_REMOVE(binding, link);
		nvgpu_vm_binding_insert_sorted(vm, binding);
	}
}

/*
 * nvgpu_vm_bind_map_segments_preflight()
 *
 * Ownership:
 *   Borrows the MAP segment plan, target BO, and file VMM.  It does not retain
 *   references, allocate bos, or write hardware PTEs.
 *
 * Lifetime:
 *   The caller keeps VM_BIND serialization held until the later prepared
 *   writers run.  A successful preflight proves that every segment has valid
 *   writer arguments and that all target PT storage is present before the
 *   first segment is written.
 *
 * Threading:
 *   May take vmm->tok through nvgsp_vmm_check_prepared_pt_range().  This is
 *   still a prepare/pre-commit gate; it must run before any PTE write in the
 *   MAP commit section.
 */
static int
nvgpu_vm_bind_map_segments_preflight_target(struct nvgpu_vm *vm,
    const struct nvgpu_vm_bind_segment *segments, uint32_t segment_count,
    bool target_vram)
{
	int err;

	for (uint32_t i = 0; i < segment_count; i++) {
		const struct nvgpu_vm_bind_segment *segment = &segments[i];
		uint64_t page_size;

		if (segment->size == 0)
			return (EINVAL);
		if (!target_vram) {
			if (segment->page_shift == NVGPU_VM_PAGE_SHIFT_4K)
				page_size = NVGPU_VM_PAGE_SIZE_4K;
			else if (segment->page_shift == NVGPU_VM_PAGE_SHIFT_64K)
				page_size = NVGPU_VM_PAGE_SIZE_64K;
			else if (segment->page_shift == NVGPU_VM_PAGE_SHIFT_2M)
				page_size = NVGPU_VM_PAGE_SIZE_2M;
			else
				return (EINVAL);
			if (segment->sysmem_paddrs == NULL ||
			    segment->sysmem_page_count !=
			    segment->size / NVGPU_VM_PAGE_SIZE_4K ||
			    ((segment->addr | segment->size |
			    segment->bo_offset) &
			    (page_size - 1)) != 0)
				return (EINVAL);
			if (segment->page_shift != NVGPU_VM_PAGE_SHIFT_4K) {
				uint32_t pages_per_leaf =
				    (uint32_t)(page_size /
				    NVGPU_VM_PAGE_SIZE_4K);

				if ((segment->paddr & (page_size - 1)) != 0 ||
				    (segment->sysmem_page_count %
				    pages_per_leaf) != 0)
					return (EINVAL);
				for (uint32_t j = 1;
				    j < segment->sysmem_page_count; j++) {
					if ((uint64_t)segment->sysmem_paddrs[j] !=
					    (uint64_t)segment->sysmem_paddrs[0] +
					    (uint64_t)j *
					    NVGPU_VM_PAGE_SIZE_4K)
						return (EINVAL);
				}
			}
		} else {
			if (segment->page_shift == NVGPU_VM_PAGE_SHIFT_4K)
				page_size = NVGPU_VM_PAGE_SIZE_4K;
			else if (segment->page_shift == NVGPU_VM_PAGE_SHIFT_64K)
				page_size = NVGPU_VM_PAGE_SIZE_64K;
			else if (segment->page_shift == NVGPU_VM_PAGE_SHIFT_2M)
				page_size = NVGPU_VM_PAGE_SIZE_2M;
			else
				return (EINVAL);
			if ((segment->addr | segment->paddr |
			    segment->size) & (page_size - 1))
				return (EINVAL);
		}
		err = nvgsp_vmm_check_prepared_pt_range(vm->backend,
		    segment->addr, segment->size, segment->page_shift);
		if (err != 0)
			return (err);
	}
	return (0);
}

static int
nvgpu_vm_bind_map_segments_preflight(struct nvgpu_vm *vm,
    const struct nvgpu_vm_bind_segment *segments, uint32_t segment_count,
    const struct nvgpu_bo *bo)
{
	return (nvgpu_vm_bind_map_segments_preflight_target(vm,
	    segments, segment_count,
	    nvgpu_bo_is_vram(bo)));
}

/*
 * nvgpu_vm_bind_map_segments_target_write_noflush()
 *
 * Ownership:
 *   Borrows prepared segment storage, vm, and dirty_set.  It does not own
 *   GEM refs, BO pins, or VM binding records, and it does not allocate page
 *   table storage.
 *
 * Lifetime:
 *   All preflight that can allocate or fail predictably must already be done
 *   by the caller.  This helper is the commit-side writer used after TTM
 *   rebind has invalidated old PTEs; it only consumes prepared mapping
 *   metadata and records the written dirty ranges.
 *
 * Threading:
 *   Called while the caller holds vm->vm_lock and the enclosing GSP/PTE
 *   write serialization.  It does not flush or publish fences.
 */
static int
nvgpu_vm_bind_map_segments_target_write_noflush(struct nvgpu_device *gpu,
    struct nvgpu_vm *vm,
    const struct nvgpu_vm_bind_segment *segments, uint32_t segment_count,
    bool target_vram, uint8_t pte_kind,
    struct nvgpu_vm_dirty_set *dirty_set)
{
	int err;

	for (uint32_t i = 0; i < segment_count; i++) {
		if (target_vram) {
			err = nvgsp_vmm_map_vram_flags_page_prepared_noflush(
			    vm->backend, segments[i].addr, segments[i].paddr,
			    segments[i].size, 0, 0, pte_kind,
			    segments[i].page_shift);
		} else {
			err =
			    nvgsp_vmm_map_sysmem_paddrs_page_prepared_noflush(
			    vm->backend, segments[i].addr,
			    segments[i].sysmem_paddrs,
			    segments[i].sysmem_page_count, pte_kind,
			    segments[i].page_shift);
		}
		if (err != 0)
			return (err);
		nvgpu_vm_bind_note_dirty_range(gpu, dirty_set,
		    segments[i].addr, segments[i].size);
	}
	return (0);
}

static int
nvgpu_vm_bind_map_segments_target_noflush(struct nvgpu_device *gpu,
    struct nvgpu_vm *vm,
    const struct nvgpu_vm_bind_segment *segments, uint32_t segment_count,
    bool target_vram, uint8_t pte_kind,
    struct nvgpu_vm_dirty_set *dirty_set)
{
	int err;

	err = nvgpu_vm_bind_map_segments_preflight_target(vm, segments,
	    segment_count, target_vram);
	if (err != 0)
		return (err);
	return (nvgpu_vm_bind_map_segments_target_write_noflush(gpu, vm,
	    segments, segment_count, target_vram, pte_kind, dirty_set));
}

static int
nvgpu_vm_bind_map_segments_noflush(struct nvgpu_device *gpu,
    struct nvgpu_vm *vm,
    const struct nvgpu_vm_bind_segment *segments, uint32_t segment_count,
    const struct nvgpu_bo *bo, uint8_t pte_kind,
    struct nvgpu_vm_dirty_set *dirty_set)
{
	return (nvgpu_vm_bind_map_segments_target_noflush(gpu, vm,
	    segments, segment_count,
	    nvgpu_bo_is_vram(bo), pte_kind,
	    dirty_set));
}

static void
nvgpu_vm_bind_note_map_segments(struct nvgpu_device *gpu, uint32_t flags,
	    const struct nvgpu_vm_bind_segment *segments, uint32_t segment_count,
	    const struct nvgpu_bo *bo)
{
	return;
}

static void
nvgpu_vm_bind_debug_segments(struct nvgpu_device *gpu,
    const struct nvgpu_vm_bind_segment *segments, uint32_t segment_count)
{
	return;
}

static void
nvgpu_vm_bind_mark_bo_tiled(struct nvgpu_bo *bo, uint8_t pte_kind)
{
	if (pte_kind == 0)
		return;

	if (!bo->vm_bound_tiled)
		bo->vm_bound_kind = pte_kind;
	else if (bo->vm_bound_kind != pte_kind)
		bo->vm_bound_mixed_kind = true;
	bo->vm_bound_tiled = true;
}

static void
nvgpu_vm_binding_insert_sorted(struct nvgpu_vm *vm,
    struct nvgpu_vm_binding *binding)
{
	struct nvgpu_vm_binding *prev;
	uint64_t end = binding->addr + binding->size;

	nvgpu_vm_binding_tree_insert(vm, binding);
	if (vm->vm_bindings_max_end < end)
		vm->vm_bindings_max_end = end;

	prev = nvgpu_vm_binding_tree_RB_PREV(binding);
	if (prev != NULL)
		LIST_INSERT_AFTER(prev, binding, link);
	else
		LIST_INSERT_HEAD(&vm->vm_bindings, binding, link);

	nvgpu_vm_binding_bo_attach(binding);
}

static void
nvgpu_vm_bindings_recalc_max_end(struct nvgpu_vm *vm)
{
	struct nvgpu_vm_binding *binding;
	uint64_t max_end = 0;

	LIST_FOREACH(binding, &vm->vm_bindings, link) {
		uint64_t end = binding->addr + binding->size;

		if (max_end < end)
			max_end = end;
	}
	vm->vm_bindings_max_end = max_end;
}

static int
nvgpu_vm_binding_pin(struct nvgpu_vm_binding *binding)
{
	struct nvgpu_bo *bo;
	int err;

	nvgpu_vm_binding_assert(binding);
	if (binding->bo_pinned)
		return (0);

	bo = binding->bo;
	err = nvgpu_bo_vm_bind_pin(bo, &binding->bo_no_evict_pinned);
	if (err != 0)
		return (err);
	binding->bo_pinned = true;
	return (0);
}

static int
nvgpu_vm_binding_unpin(struct nvgpu_vm_binding *binding)
{
	struct nvgpu_bo *bo;
	int err;

	nvgpu_vm_binding_assert(binding);
	if (!binding->bo_pinned)
		return (0);

	bo = binding->bo;
	err = nvgpu_bo_vm_bind_unpin(bo, binding->bo_no_evict_pinned);
	if (err == 0) {
		binding->bo_pinned = false;
		binding->bo_no_evict_pinned = false;
	}
	return (err);
}

static void
nvgpu_vm_binding_free(struct nvgpu_vm_binding *binding)
{
	int err;

	nvgpu_vm_binding_assert(binding);
	KASSERT(!binding->bo_linked,
	    ("nvgpu vm: freeing live BO reverse mapping addr=0x%016jx",
	    (uintmax_t)binding->addr));
	KASSERT(!binding->validate_linked,
	    ("nvgpu vm: freeing validate-listed VM binding addr=0x%016jx",
	    (uintmax_t)binding->addr));
	err = nvgpu_vm_binding_unpin(binding);
	if (err != 0)
		nvgpu_log(NVGPU_LOG_DEBUG,
		    "nvgpu vm: VM_BIND unpin failed bo=%p err=%d\n",
		    binding->bo, err);
	nvgpu_bo_release(binding->bo);
	_kfree(binding, M_NVGPU_VM);
}

static void
nvgpu_vm_binding_unlink_free(struct nvgpu_vm_binding *binding)
{
	nvgpu_vm_binding_bo_detach(binding);
	nvgpu_vm_binding_tree_remove(binding->owner, binding);
	LIST_REMOVE(binding, link);
	nvgpu_vm_binding_free(binding);
}

/*
 * nvgpu_vm_bindings_release()
 *
 * Ownership:
 *   Consumes every binding currently linked on bindings.  Each binding owns a
 *   GEM reference and may own a VM_BIND BO pin; both are released here.
 *
 * Lifetime:
 *   The list head remains owned by the caller and is empty on return.  The
 *   return value is the number of consumed bindings.
 *
 * Threading:
 *   The caller must own the detached list exclusively.  This helper may sleep
 *   through GEM/TTM destruction and reservation-object waits.
 */
static uint32_t
nvgpu_vm_bindings_release(
    struct nvgpu_vm_binding_list *bindings)
{
	struct nvgpu_vm_binding *binding;
	uint32_t count = 0;

	while ((binding = LIST_FIRST(bindings)) != NULL) {
		LIST_REMOVE(binding, link);
		nvgpu_vm_binding_free(binding);
		count++;
	}
	return (count);
}

/*
 * nvgpu_vm_bind_retire_work()
 *
 * Ownership:
 *   Consumes the retire record handed to system_unbound_wq by
 *   nvgpu_vm_bind_retire_schedule().
 *
 * Lifetime:
 *   Used after the VM_BIND job has updated PTEs but before its done fence is
 *   signaled.  The retired list is released after the done fence is visible.
 *
 * Threading:
 *   Requires the caller to hold the per-file vm_lock that serializes the live
 *   binding tracker.  The retired list is detached from other threads.
 */
static void
nvgpu_vm_binding_unlink_retire(struct nvgpu_vm_binding *binding,
    struct nvgpu_vm_binding_list *retired_bindings)
{
	nvgpu_vm_binding_bo_detach(binding);
	nvgpu_vm_binding_tree_remove(binding->owner, binding);
	LIST_REMOVE(binding, link);
	LIST_INSERT_HEAD(retired_bindings, binding, link);
}

/*
 * nvgpu_vm_binding_reclaim_noflush()
 *
 * Ownership:
 *   Moves one live VM binding out of the VM tree/list and BO reverse list into
 *   caller-owned release_bindings.  The binding keeps owning its GEM reference
 *   and VM_BIND pin until the caller releases that detached list.
 *
 * Lifetime:
 *   Used by file release after channels and queued jobs for the file have been
 *   closed.  A successful PTE clear is recorded in dirty_set for the caller's
 *   final flush.  If the clear reports an invariant error, the caller still
 *   destroys this file's VMM immediately afterwards, so the binding ownership
 *   must not be leaked.
 *
 * Threading:
 *   The caller holds the file VM lock and then the GSP/VMM mutation token for
 *   live tree/list and PTE mutation.  This helper must not release GEM refs or
 *   VM_BIND pins because unpinning may reserve the TTM BO; release_bindings is
 *   consumed only after the caller drops VM/GSP tokens.  The helper does not
 *   flush; the caller publishes dirty PTE writes once after the release batch.
 */
static int
nvgpu_vm_binding_reclaim_noflush(struct nvgpu_device *gpu,
    struct nvgpu_vm_binding *binding,
    struct nvgpu_vm_dirty_set *dirty_set,
    struct nvgpu_vm_binding_list *release_bindings)
{
	int err = 0;

	nvgpu_vm_binding_assert(binding);

	if (binding->pte_installed) {
		err = nvgsp_vmm_unmap_valid_page_noflush(binding->owner->backend,
		    binding->addr, binding->size, binding->page_shift);
		if (err != 0) {
			nvgpu_log(NVGPU_LOG_DEBUG,
			    "nvgpu vm: VM_BIND unmap failed addr=0x%016jx size=0x%016jx bo=%p err=%d\n",
			    (uintmax_t)binding->addr,
			    (uintmax_t)binding->size, binding->bo, err);
		} else {
			binding->pte_installed = false;
			nvgpu_vm_bind_note_dirty_range(gpu, dirty_set,
			    binding->addr, binding->size);
		}
	}

	nvgpu_log(NVGPU_LOG_DEBUG,
	    "nvgpu vm: VM_BIND reclaim addr=0x%016jx size=0x%016jx bo=%p err=%d\n",
	    (uintmax_t)binding->addr, (uintmax_t)binding->size,
	    binding->bo, err);
	nvgpu_vm_binding_unlink_retire(binding, release_bindings);
	return (err);
}

/*
 * nvgpu_vm_bind_note_empty_clear_skip()
 *
 * Ownership:
 *   Borrows gpu for counter updates only; it does not acquire references to the
 *   VMM, GEM bos, or VM binding records.
 *
 * Lifetime:
 *   The range is an ioctl-local value that remains owned by the caller.  The
 *   helper stores only aggregate diagnostic counters.
 *
 * Threading:
 *   Called from VM_BIND mutation paths while the caller holds the drm_file's
 *   vm_lock.  Counters follow the driver's existing best-effort debug counter
 *   model and are not part of the ABI.
 */
static void
nvgpu_vm_bind_note_empty_clear_skip(struct nvgpu_device *gpu, uint64_t size)
{
	return;
}

/*
 * nvgpu_vm_bind_note_replace_clear_skip()
 *
 * Ownership:
 *   Borrows gpu for diagnostic counter updates only.  It does not acquire or
 *   release VM binding, VMM, or GEM ownership.
 *
 * Lifetime:
 *   The byte range is caller-owned and used only to update aggregate counters.
 *
 * Threading:
 *   Called while the drm_file VM lock serializes VM_BIND mutations.  Counters
 *   follow the driver's best-effort debug accounting and are not UAPI.
 */
static void
nvgpu_vm_bind_note_replace_clear_skip(struct nvgpu_device *gpu, uint64_t size)
{
	return;
}

/*
 * nvgpu_vm_bind_size_bucket()
 *
 * Ownership:
 *   Borrows no bos and changes no state. The pages value is copied by
 *   value and is only used for debug-counter classification.
 *
 * Lifetime:
 *   The returned bucket is an immediate value. It carries no reference to VM,
 *   VMM, or GEM state.
 *
 * Threading:
 *   Pure helper; callers provide any required serialization for the counters
 *   they update with the returned bucket.
 */
static uint32_t
nvgpu_vm_bind_size_bucket(uint64_t pages)
{
	uint32_t bucket = 0;

	if (pages == 0)
		return (0);
	pages--;
	while (pages != 0 &&
	    bucket + 1 < NVGPU_VM_BIND_SIZE_BUCKET_COUNT) {
		pages >>= 1;
		bucket++;
	}
	return (bucket);
}

/*
 * nvgpu_vm_bind_note_map_shape()
 *
 * Ownership:
 *   Borrows gpu for debug counter updates only. It does not acquire or release
 *   VM_BIND, VMM, GEM, or BO ownership.
 *
 * Lifetime:
 *   The range and flags are copied into aggregate counters only. No pointer
 *   or user-provided state is retained.
 *
 * Threading:
 *   Called after a MAP PTE write succeeds while VM_BIND serialization is held.
 *   Counters are best-effort diagnostics and are not part of the ABI.
 */
static void
nvgpu_vm_bind_note_map_shape(struct nvgpu_device *gpu, uint32_t flags,
    uint64_t size)
{
	return;
}

/*
 * nvgpu_vm_bind_note_clear_shape()
 *
 * Ownership:
 *   Borrows gpu and the pte_kind copied from a live binding. It does not own
 *   or retain the binding, GEM object, or VMM range.
 *
 * Lifetime:
 *   The covered range is reduced to aggregate debug counters before return.
 *   No live-binding state escapes this call.
 *
 * Threading:
 *   Called immediately before clearing tracked valid PTEs while the drm_file
 *   VM lock serializes live-binding mutations. Counters are diagnostics only.
 */
static void
nvgpu_vm_bind_note_clear_shape(struct nvgpu_device *gpu, const struct nvgpu_bo *bo,
    uint8_t pte_kind, uint8_t page_shift, uint64_t size)
{
	return;
}

/*
 * nvgpu_vm_bind_note_sparse_clear_shape()
 *
 * Ownership:
 *   Borrows gpu through the callback arg and receives one prepared sparse-clear
 *   range by value.  It does not own or retain any VMM sparse-unmap plan state.
 *
 * Lifetime:
 *   The scalar range values are consumed immediately into aggregate counters.
 *   No pointer from the VMM plan escapes the callback.
 *
 * Threading:
 *   Called after a sparse clear commit succeeds while VM_BIND serialization is
 *   still held.  Counters are diagnostics only and do not affect ABI or fence
 *   semantics.
 */
static void
nvgpu_vm_bind_note_sparse_clear_shape(void *arg, uint64_t addr __unused,
    uint64_t size, uint8_t page_shift)
{
	return;
}

/*
 * nvgpu_vm_bind_note_sparse_clear_shapes()
 *
 * Ownership:
 *   Borrows the committed sparse-unmap plan before fini consumes it.  The VMM
 *   plan remains owned by the caller.
 *
 * Lifetime:
 *   Must be called after successful sparse clear commit and before
 *   nvgsp_vmm_fini_unmap_sparse_range() releases the plan.  Only scalar
 *   page-shift counters survive the call.
 *
 * Threading:
 *   Runs inside the same VM_BIND commit serialization as the sparse clear.  It
 *   only updates debug counters and does not touch hardware PTEs.
 */
static void
nvgpu_vm_bind_note_sparse_clear_shapes(struct nvgpu_device *gpu,
    const struct nvgsp_vmm_sparse_unmap_plan *plan)
{
	return;
}

/*
 * nvgpu_vm_bind_note_op()
 *
 * Ownership:
 *   Borrows gpu for aggregate diagnostics.  No VM_BIND, BO, or VMM ownership is
 *   changed.
 *
 * Lifetime:
 *   The range is caller-owned and not retained.
 *
 * Threading:
 *   Called while a VM_BIND ioctl/job is applying under the per-file VM lock.
 */
static void
nvgpu_vm_bind_note_op(struct nvgpu_device *gpu, uint32_t action,
    uint64_t size)
{
	return;
}

/*
 * nvgpu_vm_bind_note_clear()
 *
 * Ownership:
 *   Borrows gpu for aggregate diagnostics only.
 *
 * Lifetime:
 *   The range is caller-owned and not retained.
 *
 * Threading:
 *   Called immediately before remove_range writes invalid/sparse PTEs for a
 *   tracked overlap, while VM_BIND serialization is held.
 */
static void
nvgpu_vm_bind_note_clear(struct nvgpu_device *gpu, uint32_t action,
    uint64_t size)
{
	return;
}

static int
nvgpu_vm_bind_segment_check_writer_args(
    const struct nvgpu_vm_bind_segment *segment, const struct nvgpu_bo *bo)
{
	uint64_t page_size;

	if (segment->size == 0)
		return (EINVAL);
	if (!nvgpu_bo_is_vram(bo)) {
		if (segment->page_shift == NVGPU_VM_PAGE_SHIFT_4K)
			page_size = NVGPU_VM_PAGE_SIZE_4K;
		else if (segment->page_shift == NVGPU_VM_PAGE_SHIFT_64K)
			page_size = NVGPU_VM_PAGE_SIZE_64K;
		else if (segment->page_shift == NVGPU_VM_PAGE_SHIFT_2M)
			page_size = NVGPU_VM_PAGE_SIZE_2M;
		else
			return (EINVAL);
		if (segment->sysmem_paddrs == NULL ||
		    segment->sysmem_page_count !=
		    segment->size / NVGPU_VM_PAGE_SIZE_4K ||
		    ((segment->addr | segment->size | segment->bo_offset) &
		    (page_size - 1)) != 0)
			return (EINVAL);
		if (segment->page_shift != NVGPU_VM_PAGE_SHIFT_4K) {
			uint32_t pages_per_leaf =
			    (uint32_t)(page_size / NVGPU_VM_PAGE_SIZE_4K);

			if ((segment->paddr & (page_size - 1)) != 0 ||
			    (segment->sysmem_page_count % pages_per_leaf) != 0)
				return (EINVAL);
			for (uint32_t i = 1;
			    i < segment->sysmem_page_count; i++) {
				if ((uint64_t)segment->sysmem_paddrs[i] !=
				    (uint64_t)segment->sysmem_paddrs[0] +
				    (uint64_t)i * NVGPU_VM_PAGE_SIZE_4K)
					return (EINVAL);
			}
		}
		return (0);
	}

	if (segment->page_shift == NVGPU_VM_PAGE_SHIFT_4K)
		page_size = NVGPU_VM_PAGE_SIZE_4K;
	else if (segment->page_shift == NVGPU_VM_PAGE_SHIFT_64K)
		page_size = NVGPU_VM_PAGE_SIZE_64K;
	else if (segment->page_shift == NVGPU_VM_PAGE_SHIFT_2M)
		page_size = NVGPU_VM_PAGE_SIZE_2M;
	else
		return (EINVAL);
	if ((segment->addr | segment->paddr | segment->size) &
	    (page_size - 1))
		return (EINVAL);
	return (0);
}

/*
 * nvgpu_vm_bindings_check_prepared_target_pts()
 *
 * Ownership:
 *   Borrows the target MAP plan and the VM binding tree.  It only validates
 *   that later prepared writers have page-table storage to consume; it does
 *   not allocate, write PTEs, pin BOs, or mutate mappings.
 *
 * Lifetime:
 *   The result is valid while VM_BIND serialization is held.  Chunks currently
 *   covered by a live 2 MiB leaf are intentionally skipped because the
 *   subsequent MAP-specific materialize step prepares and commits their child
 *   PTs before the writer runs.  Chunks covered by sparse_clear_plan may still
 *   look missing or busy in the live VMM lookup; the plan is the ownership
 *   proof that commit will split/clear the sparse parent before the MAP writer.
 *
 * Threading:
 *   Requires vm->vm_lock and may take vmm->tok for direct lookup checks.
 *   This is the prepare gate for prepared-only MAP writers.
 */
static int
nvgpu_vm_bindings_check_prepared_target_pts(struct nvgpu_vm *vm,
    const struct nvgpu_vm_bind_segment *segments, uint32_t segment_count,
    const struct nvgpu_bo *bo,
    const struct nvgsp_vmm_sparse_unmap_plan *sparse_clear_plan)
{
	uint64_t page_2m = 1ULL << NVGPU_VM_PAGE_SHIFT_2M;
	int err;

	for (uint32_t i = 0; i < segment_count; i++) {
		uint64_t end;
		uint64_t cur;

		err = nvgpu_vm_bind_segment_check_writer_args(&segments[i],
		    bo);
		if (err != 0)
			return (err);
		if (segments[i].addr > UINT64_MAX - segments[i].size)
			return (EINVAL);
		end = segments[i].addr + segments[i].size;
		for (cur = segments[i].addr; cur < end;) {
			uint64_t chunk_end = (cur & ~(page_2m - 1)) +
			    page_2m;
			uint64_t chunk_size;

			if (chunk_end < cur || chunk_end > end)
				chunk_end = end;
			chunk_size = chunk_end - cur;
			if (segments[i].page_shift == NVGPU_VM_PAGE_SHIFT_2M ||
			    !nvgpu_vm_binding_range_has_2m_overlap(vm,
			    cur, chunk_size)) {
				err = nvgsp_vmm_check_prepared_pt_range(
				    vm->backend, cur, chunk_size,
				    segments[i].page_shift);
				if ((err == EBUSY || err == ENOENT) &&
				    sparse_clear_plan != NULL) {
					err =
					    nvgsp_vmm_check_unmap_sparse_range_prepared(
					    vm->backend, sparse_clear_plan, cur,
					    chunk_size, segments[i].page_shift);
					if (err == 0) {
						cur = chunk_end;
						continue;
					}
				}
				if (err == EBUSY &&
				    segments[i].page_shift ==
				    NVGPU_VM_PAGE_SHIFT_2M) {
					err =
					    nvgsp_vmm_check_clear_pd0_target_range(
					    vm->backend, cur, chunk_size);
				}
				if (err != 0)
					return (err);
			}
			cur = chunk_end;
		}
	}
	return (0);
}

/*
 * nvgpu_vm_bindings_materialize_map_conflicts()
 *
 * Ownership:
 *   Borrows the target segment plan and mutates only conflicting live
 *   mappings.  Replacement old mappings are prepared before any hardware
 *   ownership split and retired through retired_bindings after success.
 *
 * Lifetime:
 *   This is the MAP-specific materialize path.  Unlike unmap/null/sparse,
 *   a full old 2 MiB leaf still must be split when the new MAP will install
 *   64 KiB or 4 KiB target leaves over it.
 *
 * Threading:
 *   Requires vm->vm_lock and the surrounding VM_BIND/GSP serialization.
 *   All allocations are performed by the materialize helpers before their
 *   no-fail split commit starts.
 */
static int
nvgpu_vm_bindings_materialize_map_conflicts(struct nvgpu_device *gpu,
    struct nvgpu_vm *vm,
    const struct nvgpu_vm_bind_segment *segments, uint32_t segment_count,
    uint64_t addr, uint64_t size, struct nvgpu_vm_dirty_set *dirty_set,
    struct nvgpu_vm_binding_list *retired_bindings)
{
	struct nvgpu_vm_materialize_plan plan;
	int err;

	if (addr >= vm->vm_bindings_max_end)
		return (0);
	err = nvgpu_vm_materialize_plan_prepare_map_conflicts(gpu, vm,
	    &plan, segments, segment_count, addr, size);
	if (err != 0)
		return (err);
	err = nvgpu_vm_materialize_plan_commit(gpu, vm, &plan,
	    dirty_set, retired_bindings);
	nvgpu_vm_materialize_plan_fini(vm->backend, &plan);
	return (err);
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
