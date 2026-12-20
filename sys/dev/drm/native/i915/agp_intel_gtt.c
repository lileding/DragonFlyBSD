/*
 * Copyright (c) 2008-2009 Owain G. Ainsworth <oga@openbsd.org>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include "i915_drv.h"

#include <drm/intel/intel-gtt.h>
#include "intel_pci_config.h"

int
intel_gmch_probe(struct pci_dev *bridge_dev, struct pci_dev *gpu_pdev,
    void *bridge)
{
	/* The native Intel GTT API operates on the attached AGP device. */
	device_t agp = agp_find_device();

	return agp && device_get_parent(agp) == device_get_parent(gpu_pdev->dev.bsddev);
}

int
intel_gmch_enable_gtt(void)
{
	return intel_enable_gtt();
}

void
intel_gmch_gtt_get(u64 *total, phys_addr_t *base, resource_size_t *size)
{
	intel_gtt_get(total, base, size);
}

void
intel_gmch_gtt_flush(void)
{
	intel_gtt_chipset_flush();
}

void
intel_gmch_gtt_insert_sg_entries(struct sg_table *pages, unsigned int start,
    unsigned int flags)
{
	intel_gtt_insert_sg_entries(pages, start, flags);
}

void
intel_gmch_gtt_insert_page(dma_addr_t addr, unsigned int pg, unsigned int flags)
{
	struct scatterlist sg;
	struct sg_table pages = { .sgl = &sg, .nents = 1, .orig_nents = 1 };

	/* Use the SG path for its posting read and full-width DMA address. */
	sg_init_table(&sg, 1);
	sg_dma_address(&sg) = addr;
	sg_dma_len(&sg) = PAGE_SIZE;
	intel_gtt_insert_sg_entries(&pages, pg, flags);
}

void
intel_gmch_gtt_clear_range(unsigned int first, unsigned int count)
{
	if (count)
		intel_gtt_clear_range(first, count);
}

dma_addr_t
intel_gmch_gtt_read_entry(struct drm_i915_private *i915, unsigned int pg,
    bool *is_present, bool *is_local)
{
	struct pci_dev *pdev = i915->drm.pdev;
	unsigned long offset = (unsigned long)pg * sizeof(u32);
	int bar = GEN3_GTTADR_BAR;
	void __iomem *addr;
	u32 pte;

	/* Match the PTE windows used by dev/agp/intel-gtt.c. */
	if (GRAPHICS_VER(i915) >= 4) {
		bar = GEN4_GTTMMADR_BAR;
		offset += IS_G4X(i915) || GRAPHICS_VER(i915) == 5 ? SZ_2M : SZ_512K;
	}
	*is_present = false;
	*is_local = false;
	if (!drm_pci_bar_range_valid(pdev, bar, offset, sizeof(pte)))
		return 0;
	addr = pci_iomap_range(pdev, bar, offset, sizeof(pte));
	if (!addr)
		return 0;
	pte = ioread32(addr);
	pci_iounmap(pdev, addr);
	*is_present = pte & 1;
	if (INTEL_INFO(i915)->dma_mask_size == 36)
		return ((u64)(pte & 0xf0) << 28) | (pte & 0xfffff000);
	return pte & 0xfffff000;
}
