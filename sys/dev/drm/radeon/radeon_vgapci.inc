/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

/* DragonFly vgapci attachment for radeon_drv.c. */
#include <drm/drm_phys.h>

/* Keep the pre-import DragonFly loader names alongside the upstream ones. */
TUNABLE_INT("drm.radeon.vram_limit", &radeon_vram_limit);
TUNABLE_INT("drm.radeon.gart_size", &radeon_gart_size);
TUNABLE_INT("drm.radeon.benchmarking", &radeon_benchmarking);
TUNABLE_INT("drm.radeon.testing", &radeon_testing);
TUNABLE_INT("drm.radeon.runtime_pm", &radeon_runtime_pm);

/* The DRM character-device and IRQ backends expect drm_softc first. */
struct radeon_vgapci_softc {
	struct drm_softc drm;
	struct resource *vram, *mmio, *doorbell, *io;
	bool suspended;
};

static const struct pci_device_id *
radeon_vgapci_match(device_t dev)
{
	const struct pci_device_id *id;
	unsigned int family;

	if (radeon_modeset == 0 || pci_get_class(dev) != PCIC_DISPLAY)
		return NULL;
	id = linux_pci_match_device(pciidlist, dev);
	if (id == NULL)
		return NULL;
	family = id->driver_data & RADEON_FAMILY_MASK;
	if (!radeon_si_support && family >= CHIP_TAHITI && family <= CHIP_HAINAN)
		return NULL;
	if (!radeon_cik_support && family >= CHIP_BONAIRE && family <= CHIP_MULLINS)
		return NULL;
	return id;
}

static int
radeon_vgapci_probe(device_t dev)
{
	if (!radeon_vgapci_match(dev))
		return ENXIO;
	device_set_desc(dev, "ATI/AMD Radeon Graphics");
	return BUS_PROBE_DEFAULT;
}

static void
radeon_vgapci_release_bars(device_t dev, struct radeon_vgapci_softc *sc)
{
	if (sc->io)
		bus_release_resource(dev, SYS_RES_IOPORT, rman_get_rid(sc->io), sc->io);
	if (sc->mmio)
		bus_release_resource(dev, SYS_RES_MEMORY, rman_get_rid(sc->mmio), sc->mmio);
	if (sc->doorbell)
		bus_release_resource(dev, SYS_RES_MEMORY, rman_get_rid(sc->doorbell), sc->doorbell);
	if (sc->vram)
		bus_release_resource(dev, SYS_RES_MEMORY, rman_get_rid(sc->vram), sc->vram);
}

static int
radeon_vgapci_alloc_bars(device_t dev, struct radeon_vgapci_softc *sc,
    struct radeon_device *rdev, unsigned int family)
{
	int i, rid;

	/* TTM maps VRAM on demand. Only activate the register windows. */
	rid = PCIR_BAR(0);
	sc->vram = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid, RF_SHAREABLE);
	if (!sc->vram)
		return -ENXIO;
	rdev->fb_aper_offset = rman_get_start(sc->vram);
	rdev->fb_aper_size = rman_get_size(sc->vram);

	if (family >= CHIP_BONAIRE) {
		rid = PCIR_BAR(2);
		sc->doorbell = bus_alloc_resource_any(dev, SYS_RES_MEMORY,
		    &rid, RF_SHAREABLE);
		if (!sc->doorbell)
			return -ENXIO;
	}
	rid = PCIR_BAR(family >= CHIP_BONAIRE ? 5 : 2);
	sc->mmio = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid,
	    RF_ACTIVE | RF_SHAREABLE);
	if (!sc->mmio)
		return -ENXIO;
	rdev->rmmio_base = rman_get_start(sc->mmio);
	rdev->rmmio_size = rman_get_size(sc->mmio);
	rdev->rmmio = rman_get_virtual(sc->mmio);
	if (!rdev->rmmio)
		return -ENXIO;

	for (i = 0; i < 6; ++i) {
		if (!(pci_resource_flags(rdev->pdev, i) & IORESOURCE_IO))
			continue;
		rid = PCIR_BAR(i);
		sc->io = bus_alloc_resource_any(dev, SYS_RES_IOPORT, &rid,
		    RF_ACTIVE | RF_SHAREABLE);
		if (!sc->io)
			return -ENXIO;
		rdev->iot = rman_get_bustag(sc->io);
		rdev->rio_mem = rman_get_bushandle(sc->io);
		rdev->rio_mem_size = rman_get_size(sc->io);
		break;
	}
	return 0;
}

static int
radeon_vgapci_attach(device_t dev)
{
	struct radeon_vgapci_softc *sc = device_get_softc(dev);
	const struct pci_device_id *id = radeon_vgapci_match(dev);
	struct pci_dev *pdev = NULL;
	struct radeon_device *rdev;
	struct drm_device *ddev;
	vm_paddr_t start, end;
	unsigned long flags;
	int error;

	if (!id)
		return ENXIO;
	drm_init_pdev(dev, &pdev);
	error = pci_enable_device(pdev);
	if (error)
		goto fail;
	rdev = devm_drm_dev_alloc(&pdev->dev, &kms_driver,
	    struct radeon_device, ddev);
	if (IS_ERR(rdev)) {
		error = PTR_ERR(rdev);
		goto disable;
	}
	rdev->dev = &pdev->dev;
	rdev->pdev = pdev;
	ddev = &rdev->ddev;
	ddev->pdev = pdev;
	ddev->dev_private = rdev;
	sc->drm.sc_drm = ddev;
	pci_set_drvdata(pdev, ddev);
	dev_set_drvdata(&pdev->dev, ddev);

	flags = id->driver_data;
	error = radeon_vgapci_alloc_bars(dev, sc, rdev, flags & RADEON_FAMILY_MASK);
	if (error)
		goto put;
	if (pci_find_capability(pdev, PCIY_AGP))
		flags |= RADEON_IS_AGP;
	else if (pci_is_pcie(dev))
		flags |= RADEON_IS_PCIE;
	else
		flags |= RADEON_IS_PCI;
	pci_set_master(pdev);
	error = radeon_device_init(rdev, ddev, pdev, flags);
	if (error)
		goto put;
	error = radeon_modeset_init(rdev);
	if (error)
		goto fini;
	if (radeon_acpi_init(rdev))
		DRM_DEBUG("Radeon ACPI initialization failed\n");

	/* The cdev pager needs vm_pages only for CPU-visible VRAM. */
	start = rdev->mc.aper_base;
	end = start + min_t(u64, rdev->mc.visible_vram_size, rdev->mc.aper_size);
	if (end <= start) {
		error = -ENXIO;
		goto acpi;
	}
	error = -vm_phys_fictitious_reg_range(start, end, VM_MEMATTR_WRITE_COMBINING);
	if (error)
		goto acpi;
	error = drm_dev_register(ddev, flags);
	if (error) {
		vm_phys_fictitious_unreg_range(start, end);
		goto acpi;
	}

	drm_client_setup(ddev, NULL);
	return 0;

acpi:
	radeon_acpi_fini(rdev);
fini:
	radeon_modeset_fini(rdev);
	radeon_device_fini(rdev);
put:
	drm_dev_put(ddev);
	sc->drm.sc_drm = NULL;
	pci_set_drvdata(pdev, NULL);
	dev_set_drvdata(&pdev->dev, NULL);
	radeon_vgapci_release_bars(dev, sc);
disable:
	pci_disable_device(pdev);
fail:
	drm_fini_pdev(&pdev);
	return -error;
}

static int
radeon_vgapci_detach(device_t dev)
{
	/* syscons and exported buffers can outlive the last open DRM minor. */
	return EBUSY;
}

static int
radeon_vgapci_suspend(device_t dev)
{
	struct radeon_vgapci_softc *sc = device_get_softc(dev);
	int error;

	if (sc->suspended)
		return 0;
	error = radeon_suspend_kms(sc->drm.sc_drm, true, true, false);
	if (!error)
		sc->suspended = true;
	return -error;
}

static int
radeon_vgapci_resume(device_t dev)
{
	struct radeon_vgapci_softc *sc = device_get_softc(dev);
	int error;

	if (!sc->suspended)
		return 0;
	error = radeon_resume_kms(sc->drm.sc_drm, true, true);
	if (!error)
		sc->suspended = false;
	return -error;
}

static device_method_t radeon_vgapci_methods[] = {
	DEVMETHOD(device_probe, radeon_vgapci_probe),
	DEVMETHOD(device_attach, radeon_vgapci_attach),
	DEVMETHOD(device_detach, radeon_vgapci_detach),
	DEVMETHOD(device_shutdown, radeon_vgapci_suspend),
	DEVMETHOD(device_suspend, radeon_vgapci_suspend),
	DEVMETHOD(device_resume, radeon_vgapci_resume),
	DEVMETHOD_END
};

static driver_t radeon_vgapci_driver = {
	"drm", radeon_vgapci_methods, sizeof(struct radeon_vgapci_softc)
};
static devclass_t radeon_devclass;

DRIVER_MODULE(radeon, vgapci, radeon_vgapci_driver, radeon_devclass, NULL, NULL);
MODULE_DEPEND(radeon, drm, 2, 2, 2);
