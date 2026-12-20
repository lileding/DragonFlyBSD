/*
 * Copyright (c) 2014-2016 François Tigeot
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

#ifndef _LINUX_IO_H_
#define _LINUX_IO_H_

#include <linux/kernel.h>
#include <linux/bug.h>
#include <linux/err.h>
#include <sys/param.h>
#include <machine/bus_dma.h>
#include <asm/io.h>
#include <asm/page.h>

static inline void __iomem *
IOMEM_ERR_PTR(long error)
{
	return (__force void __iomem *)ERR_PTR(error);
}

int drm_mtrr_add(unsigned long, size_t, int);
int drm_mtrr_del(int, unsigned long, size_t, int);

static inline int
arch_phys_wc_add(unsigned long base, unsigned long size)
{
	/* The DragonFly kernel is PAT-enabled, do nothing */
	return 0;
}

static inline void
arch_phys_wc_del(int handle)
{
	BUG_ON(handle != 0);
}


#ifndef MEMREMAP_WB
#define MEMREMAP_WB		(1UL << 0)
#endif

static inline void *
memremap(resource_size_t offset, size_t size, unsigned long flags)
{
	(void)flags;
	return __ioremap_common(offset, size, PAT_WRITE_BACK);
}

static inline void
memunmap(void *addr)
{
	if (addr)
		iounmap(addr);
}


#ifndef MEMREMAP_WT
#define MEMREMAP_WT		(1UL << 1)
#endif
#ifndef MEMREMAP_WC
#define MEMREMAP_WC		(1UL << 2)
#endif

#endif	/* _LINUX_IO_H_ */
