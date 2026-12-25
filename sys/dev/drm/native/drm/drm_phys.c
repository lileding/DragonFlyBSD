/*-
 * Copyright 2003 Eric Anholt
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * ERIC ANHOLT BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 * $FreeBSD: head/sys/dev/drm2/drm_vm.c 235783 2012-05-22 11:07:44Z kib $"
 */

/** @file drm_vm.c
 * Support code for mmaping of DRM maps.
 */

#include <linux/mm.h>
#include <linux/slab.h>
#include <sys/mutex2.h>
#include <vm/vm_page2.h>
#include <drm/drm_phys.h>

/*
 * BARs can span many GiB.  Allocate a page of descriptors at a time
 * and keep each descriptor stable until the driver tears down the range.
 * As with the BAR itself, callers must hold the device alive during use.
 */
#define PAGES_PER_CHUNK	(PAGE_SIZE / sizeof(struct vm_page))

struct fictitious_seg {
	LIST_ENTRY(fictitious_seg) link;
	vm_paddr_t start;
	vm_paddr_t end;
	vm_memattr_t memattr;
	vm_page_t chunks[];
};

static LIST_HEAD(, fictitious_seg) segments = LIST_HEAD_INITIALIZER(segments);
static struct mtx seg_mtx = MTX_INITIALIZER("vmphy");

vm_page_t
vm_phys_fictitious_to_vm_page(vm_paddr_t pa, bool create)
{
	struct fictitious_seg *seg;
	vm_page_t m = NULL, spare = NULL;
	size_t idx, chunk;

retry:
	mtx_lock(&seg_mtx);
	LIST_FOREACH(seg, &segments, link) {
		if (pa < seg->start || pa >= seg->end)
			continue;
		idx = atop(pa - seg->start);
		chunk = idx / PAGES_PER_CHUNK;
		if (seg->chunks[chunk] == NULL) {
			if (!create)
				break;
			if (spare == NULL) {
				mtx_unlock(&seg_mtx);
				spare = kmalloc(PAGE_SIZE, M_DRM,
				    M_WAITOK | M_ZERO | M_NULLOK);
				if (spare == NULL)
					return (NULL);
				goto retry;
			}
			seg->chunks[chunk] = spare;
			spare = NULL;
		}
		m = &seg->chunks[chunk][idx % PAGES_PER_CHUNK];
		if ((m->flags & PG_FICTITIOUS) == 0) {
			if (!create) {
				m = NULL;
				break;
			}
			vm_page_initfake(m, trunc_page(pa), seg->memattr);
			atomic_clear_int(&m->busy_count, PBUSY_LOCKED);
		}
		break;
	}
	mtx_unlock(&seg_mtx);
	kfree(spare);
	return (m);
}

int
vm_phys_fictitious_reg_range(vm_paddr_t start, vm_paddr_t end,
			     vm_memattr_t memattr)
{
	struct fictitious_seg *seg, *other;
	size_t count;

	if (end <= start || ((start | end) & PAGE_MASK) != 0)
		return (EINVAL);
	count = howmany(atop(end - start), PAGES_PER_CHUNK);
	seg = kmalloc(sizeof(*seg) + count * sizeof(vm_page_t), M_DRM,
	    M_WAITOK | M_ZERO | M_NULLOK);
	if (seg == NULL)
		return (ENOMEM);
	seg->start = start;
	seg->end = end;
	seg->memattr = memattr;

	mtx_lock(&seg_mtx);
	LIST_FOREACH(other, &segments, link) {
		if (start < other->end && end > other->start) {
			mtx_unlock(&seg_mtx);
			kfree(seg);
			return (EBUSY);
		}
	}
	LIST_INSERT_HEAD(&segments, seg, link);
	mtx_unlock(&seg_mtx);
	return (0);
}

void
vm_phys_fictitious_unreg_range(vm_paddr_t start, vm_paddr_t end)
{
	struct fictitious_seg *seg;
	size_t count, i;

	mtx_lock(&seg_mtx);
	LIST_FOREACH(seg, &segments, link) {
		if (seg->start == start && seg->end == end) {
			LIST_REMOVE(seg, link);
			break;
		}
	}
	mtx_unlock(&seg_mtx);
	if (seg == NULL) {
		KASSERT(0, ("Unregistering not registered fictitious range"));
		return;
	}
	count = howmany(atop(end - start), PAGES_PER_CHUNK);
	/*
	 * The caller has stopped new faults, but vm_fault can still hold
	 * the page busy after the pager returned it, through pmap_enter().
	 */
	for (i = 0; i < count; ++i) {
		vm_page_t pages = seg->chunks[i];

		if (pages == NULL)
			continue;
		for (size_t j = 0; j < PAGES_PER_CHUNK; ++j) {
			if (pages[j].flags & PG_FICTITIOUS) {
				vm_page_busy_wait(&pages[j], TRUE, "drmphys");
				vm_page_wakeup(&pages[j]);
			}
		}
		kfree(pages);
	}
	kfree(seg);
}
