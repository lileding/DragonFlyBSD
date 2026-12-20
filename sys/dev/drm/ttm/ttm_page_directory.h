/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

#ifndef _DFLY_TTM_PAGE_DIRECTORY_H_
#define _DFLY_TTM_PAGE_DIRECTORY_H_

/*
 * Only the native pool needs the KVA returned by dma_alloc_coherent().
 * Keep its allocation records with the page directory, including for
 * plain TTs where the driver does not request a DMA address array.
 */
struct ttm_page_directory {
	struct ttm_pool_dma *dma;
	struct vm_page *pages[];
};

static inline struct ttm_page_directory *
ttm_page_directory(struct ttm_tt *tt)
{
	return container_of(tt->pages, struct ttm_page_directory, pages[0]);
}

#endif
