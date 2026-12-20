/*
 * Copyright (c) 2015-2020 François Tigeot <ftigeot@wolfpond.org>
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

#ifndef _LINUX_IOMAPPING_H_
#define _LINUX_IOMAPPING_H_

#include <linux/types.h>
#include <linux/bug.h>
#include <linux/io.h>
#include <asm/page.h>

#include <asm/iomap.h>

struct io_mapping {
	resource_size_t base;
	unsigned long size;
	unsigned long prot;
	void *vaddr;
};

static inline void *
io_mapping_map_wc(struct io_mapping *mapping,
		  unsigned long offset,
		  unsigned long size)
{
	if (!mapping->vaddr || offset >= mapping->size ||
	    size > mapping->size - offset)
		return NULL;
	return (char *)mapping->vaddr + offset;
}

static inline void *
io_mapping_map_atomic_wc(struct io_mapping *mapping, unsigned long offset)
{
	return io_mapping_map_wc(mapping, offset, PAGE_SIZE);
}

static inline void
io_mapping_unmap(void *vaddr)
{
	/* The entire aperture belongs to io_mapping_fini(). */
}

static inline void
io_mapping_unmap_atomic(void *vaddr)
{
	/* The entire aperture belongs to io_mapping_fini(). */
}

static inline struct io_mapping *
io_mapping_init_wc(struct io_mapping *iomap,
		   resource_size_t base,
		   unsigned long size)
{
	iomap->base = base;
	iomap->size = size;
	iomap->vaddr = ioremap_wc(base, size);
	if (!iomap->vaddr)
		return NULL;
	iomap->prot = pgprot_writecombine(PAGE_KERNEL_IO);

	return iomap;
}

static inline void
io_mapping_fini(struct io_mapping *mapping)
{
	iounmap(mapping->vaddr);
	mapping->vaddr = NULL;
}


#ifndef io_mapping_map_local_wc
#define io_mapping_map_local_wc(mapping, offset) io_mapping_map_atomic_wc((mapping), (offset))
#define io_mapping_unmap_local(vaddr) io_mapping_unmap_atomic(vaddr)
#endif

#endif	/* _LINUX_IOMAPPING_H_ */
