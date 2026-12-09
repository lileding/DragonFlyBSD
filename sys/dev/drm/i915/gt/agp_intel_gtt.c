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

#include "../i915_drv.h"

#ifdef __DragonFly__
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
	if (offset + sizeof(pte) > pci_resource_len(pdev, bar))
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
#else
/* MCH IFP BARs */
#define I915_IFPADDR	0x60
#define I965_IFPADDR	0x70

extern struct cfdriver inteldrm_cd;

#ifdef __amd64__
#define membar_producer_wc()	__asm volatile("sfence":::"memory")
#else
#define membar_producer_wc()	__asm volatile(\
				"lock; addl $0,0(%%esp)":::"memory")
#endif

/*
 * We're intel IGD, bus 0 function 0 dev 0 should be the GMCH, so it should
 * be Intel
 */
int
inteldrm_gmch_match(struct pci_attach_args *pa)
{
	if (pa->pa_bus == 0 && pa->pa_device == 0 && pa->pa_function == 0 &&
	    PCI_VENDOR(pa->pa_id) == PCI_VENDOR_INTEL &&
	    PCI_CLASS(pa->pa_class) == PCI_CLASS_BRIDGE &&
	    PCI_SUBCLASS(pa->pa_class) == PCI_SUBCLASS_BRIDGE_HOST)
		return (1);
	return (0);
}

void
i915_alloc_ifp(struct drm_i915_private *dev_priv, struct pci_attach_args *bpa)
{
	bus_addr_t	addr;
	u_int32_t	reg;

	dev_priv->ifp.i9xx.bst = bpa->pa_memt;

	reg = pci_conf_read(bpa->pa_pc, bpa->pa_tag, I915_IFPADDR);
	if (reg & 0x1) {
		addr = (bus_addr_t)reg;
		addr &= ~0x1;
		/* XXX extents ... need data on whether bioses alloc or not. */
		if (bus_space_map(bpa->pa_memt, addr, PAGE_SIZE, 0,
		    &dev_priv->ifp.i9xx.bsh) != 0)
			goto nope;
		return;
	} else if (bpa->pa_memex == NULL ||
	    extent_alloc_subregion(bpa->pa_memex, 0x100000, 0xffffffff,
	    PAGE_SIZE, PAGE_SIZE, 0, 0, 0, &addr) ||
	    bus_space_map(bpa->pa_memt, addr, PAGE_SIZE, 0,
	    &dev_priv->ifp.i9xx.bsh))
		goto nope;

	pci_conf_write(bpa->pa_pc, bpa->pa_tag, I915_IFPADDR, addr | 0x1);

	return;

nope:
	dev_priv->ifp.i9xx.bsh = 0;
	printf("%s: no ifp\n", dev_priv->sc_dev.dv_xname);
}

void
i965_alloc_ifp(struct drm_i915_private *dev_priv, struct pci_attach_args *bpa)
{
	bus_addr_t	addr;
	u_int32_t	lo, hi;

	dev_priv->ifp.i9xx.bst = bpa->pa_memt;

	hi = pci_conf_read(bpa->pa_pc, bpa->pa_tag, I965_IFPADDR + 4);
	lo = pci_conf_read(bpa->pa_pc, bpa->pa_tag, I965_IFPADDR);
	if (lo & 0x1) {
		addr = (((u_int64_t)hi << 32) | lo);
		addr &= ~0x1;
		/* XXX extents ... need data on whether bioses alloc or not. */
		if (bus_space_map(bpa->pa_memt, addr, PAGE_SIZE, 0,
		    &dev_priv->ifp.i9xx.bsh) != 0)
			goto nope;
		return;
	} else if (bpa->pa_memex == NULL ||
	    extent_alloc_subregion(bpa->pa_memex, 0x100000, 0xffffffff,
	    PAGE_SIZE, PAGE_SIZE, 0, 0, 0, &addr) ||
	    bus_space_map(bpa->pa_memt, addr, PAGE_SIZE, 0,
	    &dev_priv->ifp.i9xx.bsh))
		goto nope;

	pci_conf_write(bpa->pa_pc, bpa->pa_tag, I965_IFPADDR + 4,
	    upper_32_bits(addr));
	pci_conf_write(bpa->pa_pc, bpa->pa_tag, I965_IFPADDR,
	    (addr & 0xffffffff) | 0x1);

	return;

nope:
	dev_priv->ifp.i9xx.bsh = 0;
	printf("%s: no ifp\n", dev_priv->sc_dev.dv_xname);
}

void
intel_gtt_chipset_setup(struct drm_device *dev)
{
	struct drm_i915_private *dev_priv = dev->dev_private;
	struct pci_attach_args bpa;

	if (GRAPHICS_VER(dev_priv) >= 6)
		return;

	if (pci_find_device(&bpa, inteldrm_gmch_match) == 0) {
		printf("%s: can't find GMCH\n",
		    dev_priv->sc_dev.dv_xname);
		return;
	}

	/* Set up the IFP for chipset flushing */
	if (GRAPHICS_VER(dev_priv) >= 4 || IS_G33(dev_priv)) {
		i965_alloc_ifp(dev_priv, &bpa);
	} else if (GRAPHICS_VER(dev_priv) == 3) {
		i915_alloc_ifp(dev_priv, &bpa);
	} else {
		int nsegs;
		/*
		 * I8XX has no flush page mechanism, we fake it by writing until
		 * the cache is empty. allocate a page to scribble on
		 */
		dev_priv->ifp.i8xx.kva = NULL;
		if (bus_dmamem_alloc(dev_priv->dmat, PAGE_SIZE, 0, 0,
		    &dev_priv->ifp.i8xx.seg, 1, &nsegs, BUS_DMA_WAITOK) == 0) {
			if (bus_dmamem_map(dev_priv->dmat, &dev_priv->ifp.i8xx.seg,
			    1, PAGE_SIZE, &dev_priv->ifp.i8xx.kva, 0) != 0) {
				bus_dmamem_free(dev_priv->dmat,
				    &dev_priv->ifp.i8xx.seg, nsegs);
				dev_priv->ifp.i8xx.kva = NULL;
			}
		}
	}
}

int
intel_gmch_enable_gtt(void)
{
	struct drm_i915_private *dev_priv = (void *)inteldrm_cd.cd_devs[0];

	intel_gtt_chipset_setup(&dev_priv->drm);
	return 1;
}

int
intel_gmch_probe(struct pci_dev *bridge_dev, struct pci_dev *gpu_pdev,
    void *bridge)
{
	return 1;
}

void
intel_gmch_gtt_get(u64 *gtt_total,
    phys_addr_t *mappable_base, resource_size_t *mappable_end)
{
	struct drm_i915_private *dev_priv = (void *)inteldrm_cd.cd_devs[0];
	struct agp_info *ai = &dev_priv->drm.agp->info;
	
	*gtt_total = ai->ai_aperture_size;
	*mappable_base = ai->ai_aperture_base;
	*mappable_end = ai->ai_aperture_size;
}

void
intel_gmch_gtt_flush(void)
{
	struct drm_i915_private *dev_priv = (void *)inteldrm_cd.cd_devs[0];

	/*
	 * Write to this flush page flushes the chipset write cache.
	 * The write will return when it is done.
	 */
	if (GRAPHICS_VER(dev_priv) >= 3) {
	    if (dev_priv->ifp.i9xx.bsh != 0)
		bus_space_write_4(dev_priv->ifp.i9xx.bst,
		    dev_priv->ifp.i9xx.bsh, 0, 1);
	} else {
		int i;
#define I830_HIC        0x70
		i915_reg_t hic = _MMIO(I830_HIC);

		wbinvd_on_all_cpus();

		intel_uncore_write(&dev_priv->uncore, hic,
		    (intel_uncore_read(&dev_priv->uncore, hic) | (1<<31)));
		for (i = 1000; i; i--) {
			if (!(intel_uncore_read(&dev_priv->uncore, hic) & (1<<31)))
				break;
			delay(100);
		}

	}
}

void
intel_gmch_remove(void)
{
}

void
intel_gmch_gtt_insert_sg_entries(struct sg_table *pages, unsigned int pg_start,
    unsigned int flags)
{
	struct drm_i915_private *dev_priv = (void *)inteldrm_cd.cd_devs[0];
	struct agp_softc *sc = dev_priv->drm.agp->agpdev;
	bus_addr_t addr = sc->sc_apaddr + pg_start * PAGE_SIZE;
	struct sg_page_iter sg_iter;

	for_each_sg_page(pages->sgl, &sg_iter, pages->nents, 0) {
		sc->sc_methods->bind_page(sc->sc_chipc, addr,
		    sg_page_iter_dma_address(&sg_iter), flags);
		addr += PAGE_SIZE;
	}
	membar_producer_wc();
	intel_gmch_gtt_flush();
}

void
intel_gmch_gtt_insert_page(dma_addr_t addr, unsigned int pg,
    unsigned int flags)
{
	struct drm_i915_private *dev_priv = (void *)inteldrm_cd.cd_devs[0];
	struct agp_softc *sc = dev_priv->drm.agp->agpdev;
	bus_addr_t apaddr = sc->sc_apaddr + (pg * PAGE_SIZE);
	sc->sc_methods->bind_page(sc->sc_chipc, apaddr, addr, flags);
	intel_gmch_gtt_flush();
}

void
intel_gmch_gtt_clear_range(unsigned int first_entry, unsigned int num_entries)
{
	struct drm_i915_private *dev_priv = (void *)inteldrm_cd.cd_devs[0];
	struct agp_softc *sc = dev_priv->drm.agp->agpdev;
	bus_addr_t addr = sc->sc_apaddr + first_entry * PAGE_SIZE;
	int i;

	for (i = 0; i < num_entries; i++) {
		sc->sc_methods->unbind_page(sc->sc_chipc, addr);
		addr += PAGE_SIZE;
	}
	membar_producer_wc();
}

dma_addr_t
intel_gmch_gtt_read_entry(unsigned int pg, bool *is_present, bool *is_local)
{
	struct drm_i915_private *dev_priv = (void *)inteldrm_cd.cd_devs[0];
	struct agp_softc *sc = dev_priv->drm.agp->agpdev;
	bus_addr_t apaddr = sc->sc_apaddr + (pg * PAGE_SIZE);

	*is_present = apaddr & 1;
	*is_local = false;

	if (INTEL_INFO(dev_priv)->dma_mask_size == 36)
		apaddr = ((apaddr & 0xf0) << 28) | (apaddr & 0xfffff000);
	else
		apaddr = apaddr & 0xfffff000;

	return apaddr;
}

#endif /* __DragonFly__ */
