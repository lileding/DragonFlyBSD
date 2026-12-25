// SPDX-License-Identifier: MIT
/*
 * Copyright © 2024 Intel Corporation
 */

#include <linux/slab.h>
#include <drm/drm_device.h>
#include <drm/drm_print.h>
#include <drm/ttm/ttm_backup.h>

#include <linux/export.h>
#include <linux/swap.h>

#include <vm/vm_pager.h>

/* Handles are one-based. Keep the swap object alive until every page
 * has been restored, so a failed page-in can safely be retried. */
int
ttm_backup_copy_page(vm_object_t obj, struct vm_page *dst, pgoff_t handle,
    bool intr)
{
	vm_page_t page;
	int error = 0;

	if (!handle || handle > obj->size || !dst)
		return -EINVAL;
	VM_OBJECT_LOCK(obj);
	vm_object_pip_add(obj, 1);
	page = vm_page_grab(obj, handle - 1, VM_ALLOC_NORMAL | VM_ALLOC_RETRY);
	if (page->valid != VM_PAGE_BITS_ALL &&
	    (!vm_pager_has_page(obj, handle - 1) ||
	    vm_pager_get_page(obj, handle - 1, &page, 1) != VM_PAGER_OK)) {
		vm_page_free(page);
		error = -EIO;
	} else {
		pmap_copy_page(VM_PAGE_TO_PHYS(page), VM_PAGE_TO_PHYS(dst));
		vm_page_wakeup(page);
	}
	vm_object_pip_wakeup(obj);
	VM_OBJECT_UNLOCK(obj);
	return error;
}

s64
ttm_backup_backup_page(vm_object_t obj, struct vm_page *src, bool writeback,
    pgoff_t idx, gfp_t page_gfp, gfp_t alloc_gfp)
{
	vm_page_t page;

	if (idx >= obj->size || !src)
		return -EINVAL;
	VM_OBJECT_LOCK(obj);
	vm_object_pip_add(obj, 1);
	if (gfpflags_allow_blocking(alloc_gfp)) {
		page = vm_page_grab(obj, idx, VM_ALLOC_NORMAL | VM_ALLOC_RETRY);
	} else {
		int busy;

		/* Even without VM_ALLOC_RETRY, vm_page_grab() can sleep. */
		page = vm_page_lookup_busy_try(obj, idx, TRUE, &busy);
		if (busy)
			page = NULL;
		else if (!page)
			page = vm_page_alloc(obj, idx, VM_ALLOC_NORMAL | VM_ALLOC_NULL_OK);
	}
	if (!page) {
		vm_object_pip_wakeup(obj);
		VM_OBJECT_UNLOCK(obj);
		return -ENOMEM;
	}
	pmap_copy_page(VM_PAGE_TO_PHYS(src), VM_PAGE_TO_PHYS(page));
	page->valid = VM_PAGE_BITS_ALL;
	vm_page_dirty(page);
	vm_page_deactivate(page);
	vm_page_wakeup(page);
	vm_object_pip_wakeup(obj);
	VM_OBJECT_UNLOCK(obj);
	return idx + 1;
}

/**
 * ttm_backup_fini() - Free the struct backup resources after last use.
 * @backup: Pointer to the struct backup whose resources to free.
 *
 * After a call to this function, it's illegal to use the @backup pointer.
 */
void ttm_backup_fini(struct vm_object *backup)
{
	vm_object_deallocate(backup);
}

/**
 * ttm_backup_bytes_avail() - Report the approximate number of bytes of backup space
 * left for backup.
 *
 * This function is intended also for driver use to indicate whether a
 * backup attempt is meaningful.
 *
 * Return: An approximate size of backup space available.
 */
u64 ttm_backup_bytes_avail(void)
{
	/*
	 * The idea behind backing up to shmem is that shmem objects may
	 * eventually be swapped out. So no point swapping out if there
	 * is no or low swap-space available. But the accuracy of this
	 * number also depends on shmem actually swapping out backed-up
	 * shmem objects without too much buffering.
	 */
	return (u64)get_nr_swap_pages() << PAGE_SHIFT;
}
EXPORT_SYMBOL_GPL(ttm_backup_bytes_avail);

/**
 * ttm_backup_shmem_create() - Create a shmem-based struct backup.
 * @size: The maximum size (in bytes) to back up.
 *
 * Create a backup utilizing shmem objects.
 *
 * Return: A pointer to a struct file on success,
 * an error pointer on error.
 */
struct vm_object *ttm_backup_shmem_create(loff_t size)
{
	vm_object_t obj = swap_pager_alloc(NULL, size, VM_PROT_DEFAULT, 0);

	return obj ? obj : ERR_PTR(-ENOMEM);
}
