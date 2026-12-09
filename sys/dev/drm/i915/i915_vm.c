/* SPDX-License-Identifier: MIT */
/* DragonFly backing pages for i915 shmem objects. */

#include <vm/vm_extern.h>
#include <linux/highmem.h>
#include <linux/iosys-map.h>
#include <linux/scatterlist.h>
#include <linux/shmem_fs.h>

#include "gt/shmem_utils.h"

/* DragonFly applies the cache attribute to the entire VM object. Do not
 * change it under an existing mapping with a different cache policy. */
struct vm_object *
i915_vm_reference(struct vm_object *vm, vm_memattr_t attr)
{
	if (!vm)
		return NULL;
	vm_object_hold(vm);
	if (vm->memattr != attr && vm->ref_count != 1) {
		vm_object_drop(vm);
		return NULL;
	}
	vm->memattr = attr;
	vm_object_reference_locked(vm);
	vm_object_drop(vm);
	return vm;
}

/* Device PFNs may be discontiguous and need not have vm_page entries. */
void *
i915_vm_map_wc(const unsigned long *pfns, size_t count)
{
	vm_offset_t va;
	size_t i;

	if (!count || count > INT_MAX || count > SIZE_MAX / PAGE_SIZE)
		return NULL;
	va = kmem_alloc_nofault(kernel_map, ptoa(count), VM_SUBSYS_DRM_VMAP,
	    PAGE_SIZE);
	if (!va)
		return NULL;
	for (i = 0; i < count; i++)
		pmap_kenter(va + ptoa(i), ptoa(pfns[i]));
	pmap_change_attr(va, count, VM_MEMATTR_WRITE_COMBINING);
	return (void *)va;
}

void
i915_vm_unmap_wc(void *ptr, size_t count)
{
	pmap_qremove((vm_offset_t)ptr, count);
	kmem_free(kernel_map, (vm_offset_t)ptr, ptoa(count));
}

void
i915_vm_unpin_pages(struct sg_table *st, unsigned int count, bool dirty, bool accessed)
{
	struct scatterlist *sg;
	unsigned int i;

	for_each_sg(st->sgl, sg, count, i) {
		struct page *page = sg_page(sg);

		if (dirty)
			set_page_dirty(page);
		if (accessed)
			vm_page_flag_set((vm_page_t)page, PG_REFERENCED);
		put_page(page);
	}
	sg_free_table(st);
}

int
i915_vm_pin_pages(struct vm_object *uao, size_t size, struct sg_table *st)
{
	struct scatterlist *sg;
	unsigned int i;
	int ret;

	if (!uao || !size || offset_in_page(size) || atop(size) > uao->size)
		return -EINVAL;
	if (atop(size) > UINT_MAX)
		return -E2BIG;

	/* One entry per wired page, including across chained SG tables. */
	ret = sg_alloc_table(st, atop(size), GFP_KERNEL | __GFP_NOWARN);
	if (ret)
		return ret;
	for_each_sg(st->sgl, sg, st->orig_nents, i) {
		struct page *page = shmem_read_mapping_page(uao, i);

		if (IS_ERR(page)) {
			i915_vm_unpin_pages(st, i, false, false);
			return PTR_ERR(page);
		}
		sg_set_page(sg, page, PAGE_SIZE, 0);
	}
	return 0;
}

/* shmem_read_mapping_page() wires exactly one page until put_page(). */
static int
uao_copy(struct vm_object *uao, loff_t off, void *buf, struct iosys_map *map,
	 size_t map_off, size_t len, bool write)
{
	if (off < 0 || (u64)off > ptoa(uao->size) ||
	    len > ptoa(uao->size) - off || (map && map_off > SIZE_MAX - len))
		return -EINVAL;

	while (len) {
		size_t pos = offset_in_page(off);
		size_t n = min_t(size_t, PAGE_SIZE - pos, len);
		struct page *page = shmem_read_mapping_page(uao, OFF_TO_IDX(off));
		void *addr;

		if (IS_ERR(page))
			return PTR_ERR(page);
		addr = kmap(page);
		if (write) {
			memcpy(addr + pos, buf, n);
			set_page_dirty(page);
		} else if (map) {
			iosys_map_memcpy_to(map, map_off, addr + pos, n);
		} else {
			memcpy(buf, addr + pos, n);
		}
		kunmap(page);
		put_page(page);
		if (map)
			map_off += n;
		else
			buf += n;
		off += n;
		len -= n;
	}
	return 0;
}

int uao_read_to_iosys_map(struct vm_object *uao, loff_t off,
			    struct iosys_map *map, size_t map_off, size_t len)
{
	return uao_copy(uao, off, NULL, map, map_off, len, false);
}

int uao_read(struct vm_object *uao, loff_t off, void *dst, size_t len)
{
	return uao_copy(uao, off, dst, NULL, 0, len, false);
}

int uao_write(struct vm_object *uao, loff_t off, const void *src, size_t len)
{
	return uao_copy(uao, off, (void *)src, NULL, 0, len, true);
}
