/*
 * Copyright (c) 2017-2019 François Tigeot <ftigeot@wolfpond.org>
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice unmodified, this list of conditions, and the following
 *    disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include <sys/queue.h>
#include <vm/vm_extern.h>

#include <linux/vmalloc.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <asm/pgtable.h>

struct vmap {
	void *addr;
	int npages;
	SLIST_ENTRY(vmap) vm_vmaps;
};

struct lock vmap_lock = LOCK_INITIALIZER("dlvml", 0, LK_CANRECURSE);

SLIST_HEAD(vmap_list_head, vmap) vmap_list = SLIST_HEAD_INITIALIZER(vmap_list);

/* Device PFNs may be discontiguous and need not have vm_page entries. */
static void *
vmap_pages(struct vm_page **pages, const unsigned long *pfns, size_t count,
    pgprot_t prot)
{
	struct vmap *vmp;
	vm_offset_t off;
	size_t size;

	if ((!pages && !pfns) || !count || count > INT_MAX ||
	    count > SIZE_MAX / PAGE_SIZE)
		return NULL;
	size = count * PAGE_SIZE;
	off = kmem_alloc_nofault(kernel_map, size,
				 VM_SUBSYS_DRM_VMAP, PAGE_SIZE);
	if (off == 0)
		return (NULL);

	vmp = kmalloc(sizeof(*vmp), M_DRM, M_WAITOK | M_ZERO);
	vmp->addr = (void *)off;
	vmp->npages = count;
	if (pfns) {
		for (size_t i = 0; i < count; i++)
			pmap_kenter(off + ptoa(i), ptoa(pfns[i]));
	} else {
		pmap_qenter(off, pages, count);
	}
	/* Apply explicit cache overrides to the new KVA, never to the DMAP. */
	switch (pgprot_val(prot) & _PAGE_CACHE_MASK) {
	case _PAGE_CACHE_WC:
		pmap_change_attr(off, count, VM_MEMATTR_WRITE_COMBINING);
		break;
	case _PAGE_CACHE_UC_MINUS:
		pmap_change_attr(off, count, VM_MEMATTR_UNCACHEABLE);
		break;
	}
	lockmgr(&vmap_lock, LK_EXCLUSIVE);
	SLIST_INSERT_HEAD(&vmap_list, vmp, vm_vmaps);
	lockmgr(&vmap_lock, LK_RELEASE);

	return (void *)off;
}

void *
vmap(struct vm_page **pages, unsigned int count, unsigned long flags,
    pgprot_t prot)
{
	return vmap_pages(pages, NULL, count, prot);
}

void *
vmap_pfn(const unsigned long *pfns, size_t count, pgprot_t prot)
{
	return vmap_pages(NULL, pfns, count, prot);
}

void
vunmap(const void *addr, size_t size)
{
	struct vmap *vmp, **prev;

	lockmgr(&vmap_lock, LK_EXCLUSIVE);
	SLIST_FOREACH_PREVPTR(vmp, prev, &vmap_list, vm_vmaps) {
		if (vmp->addr == addr) {
			*prev = SLIST_NEXT(vmp, vm_vmaps);
			break;
		}
	}
	lockmgr(&vmap_lock, LK_RELEASE);
	if (vmp == NULL)
		return;

	/* TTM passes the whole BO size even for a partial kmap. */
	size = (size_t)vmp->npages * PAGE_SIZE;
	pmap_qremove((vm_offset_t)addr, vmp->npages);
	kmem_free(kernel_map, (vm_offset_t)addr, size);
	kfree(vmp);
}

int
is_vmalloc_addr(const void *x)
{
	struct vmap *vmp;
	int found = 0;

	lockmgr(&vmap_lock, LK_SHARED);
	SLIST_FOREACH(vmp, &vmap_list, vm_vmaps) {
		if (vmp->addr == x) {
			found = 1;
			break;
		}
	}
	lockmgr(&vmap_lock, LK_RELEASE);
	return found;
}

void *
vmalloc(unsigned long size)
{
	return kmalloc(size, M_DRM, M_WAITOK);
}

void *
vzalloc(unsigned long size)
{
	return kmalloc(size, M_DRM, M_WAITOK | M_ZERO);
}

/* allocate zeroed virtually contiguous memory for userspace */
void *
vmalloc_user(unsigned long size)
{
	return vzalloc(size);
}

void
vfree(const void *addr)
{
	void *nc_addr;

	memcpy(&nc_addr, &addr, sizeof(void *));
	kfree(nc_addr);
}

void *
kvmalloc_array(size_t n, size_t size, gfp_t flags)
{
	return kmalloc_array(n, size, flags);
}
