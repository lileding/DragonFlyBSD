/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

/* DragonFly vgapci attachment for i915. */

#include <sys/bus.h>
#include <sys/module.h>
#include <sys/pciio.h>
#include <bus/pci/pcivar.h>
#include <drm/drm_drv.h>

#include "i915_drv.h"
#include "i915_driver.h"
#include "i915_pci.h"
#include "intel_pci_config.h"
#include "display/intel_display_device.h"

extern const struct pci_device_id pciidlist[];

/*
 * Display, graphics and media read GMD_ID before uncore setup. Share the
 * register window for those synchronous probes and leave the GTT unmapped.
 */
struct intel_display *
i915_probe_early(struct drm_i915_private *i915)
{
	struct pci_dev *pdev = i915->drm.pdev;
	struct i915_early_regs regs;
	struct intel_display *display;
	void __iomem *addr = NULL;

	if (HAS_GMD_ID(i915)) {
		/* Meteor Lake and later have 4 MiB of registers in BAR0. */
		if (!drm_pci_bar_range_valid(pdev, 0, 0, SZ_4M))
			return ERR_PTR(-ENODEV);
		addr = pci_iomap(pdev, 0, SZ_4M);
		if (!addr)
			return ERR_PTR(-EIO);
		regs.bst = X86_64_BUS_SPACE_MEM;
		regs.bsh = (bus_space_handle_t)addr;
		i915->vga_regs = &regs;
	}

	display = intel_display_device_probe(pdev);
	if (!IS_ERR(display))
		intel_device_info_runtime_init_early(i915);
	if (addr) {
		i915->vga_regs = NULL;
		pci_iounmap(pdev, addr);
	}
	return display;
}

static DEFINE_MUTEX(i915_init_lock);
static bool i915_initialized;

bool
i915_pci_resource_valid(struct pci_dev *pdev, int bar)
{
	return drm_pci_bar_range_valid(pdev, bar, 0, 1);
}

static const struct pci_device_id *
i915_match(device_t dev)
{
	const struct pci_device_id *id;
	const struct intel_device_info *info;

	if (pci_get_vendor(dev) != PCI_VENDOR_ID_INTEL || pci_get_function(dev))
		return NULL;
	id = linux_pci_match_device(pciidlist, dev);
	if (!id)
		return NULL;
	info = (const struct intel_device_info *)id->driver_data;
	return info->require_force_probe ? NULL : id;
}

static int
i915_probe(device_t dev)
{
	if (!i915_match(dev))
		return ENXIO;
	device_set_desc(dev, "Intel Graphics");
	return BUS_PROBE_DEFAULT;
}

static int
i915_attach(device_t dev)
{
	struct drm_softc *sc = device_get_softc(dev);
	const struct pci_device_id *id = i915_match(dev);
	const struct intel_device_info *info;
	struct drm_i915_private *i915;
	struct pci_dev *pdev = NULL;
	int error = 0;

	if (!id)
		return ENXIO;
	mutex_lock(&i915_init_lock);
	if (!i915_initialized) {
		error = i915_init();
		i915_initialized = error == 0;
	}
	mutex_unlock(&i915_init_lock);
	if (error)
		return -error;

	drm_init_pdev(dev, &pdev);
	if (!pdev)
		return ENOMEM;
	info = (const struct intel_device_info *)id->driver_data;
	if (!i915_pci_resource_valid(pdev,
	    intel_mmio_bar(info->__runtime.graphics.ip.ver))) {
		error = -ENXIO;
		goto fail;
	}
	error = pci_enable_device(pdev);
	if (error)
		goto fail;
	i915 = i915_driver_create(pdev, id);
	if (IS_ERR(i915)) {
		error = PTR_ERR(i915);
		pci_disable_device(pdev);
		goto fail;
	}
	sc->sc_drm = &i915->drm;
	error = i915_driver_probe(i915, id);
	if (!error) {
		i915_error_sysctls(dev, i915);
		return 0;
	}
	drm_dev_put(sc->sc_drm);
	sc->sc_drm = NULL;
fail:
	drm_fini_pdev(&pdev);
	return -error;
}

static int
i915_detach(device_t dev)
{
	/* Live teardown is not supported yet. */
	return EBUSY;
}

static int
i915_shutdown(device_t dev)
{
	struct drm_softc *sc = device_get_softc(dev);

	i915_driver_shutdown(to_i915(sc->sc_drm));
	return 0;
}

static int
i915_suspend(device_t dev)
{
	struct drm_softc *sc = device_get_softc(dev);

	return -i915_driver_suspend(to_i915(sc->sc_drm));
}

static int
i915_resume(device_t dev)
{
	struct drm_softc *sc = device_get_softc(dev);

	return -i915_driver_resume(to_i915(sc->sc_drm));
}

static device_method_t i915_methods[] = {
	DEVMETHOD(device_probe, i915_probe),
	DEVMETHOD(device_attach, i915_attach),
	DEVMETHOD(device_detach, i915_detach),
	DEVMETHOD(device_shutdown, i915_shutdown),
	DEVMETHOD(device_suspend, i915_suspend),
	DEVMETHOD(device_resume, i915_resume),
	DEVMETHOD_END
};

/* vgapci pre-creates the child named "drm". */
static driver_t i915_driver = { "drm", i915_methods, sizeof(struct drm_softc) };
static devclass_t i915_devclass;
DRIVER_MODULE(i915, vgapci, i915_driver, i915_devclass, NULL, NULL);
MODULE_DEPEND(i915, drm, 2, 2, 2);
MODULE_DEPEND(i915, agp, 1, 1, 1);

int
i915_driver_suspend(struct drm_i915_private *i915)
{
	int ret;

	ret = i915_drm_prepare(&i915->drm);
	if (ret)
		return ret;
	ret = i915_drm_suspend(&i915->drm);
	if (!ret) {
		ret = i915_drm_suspend_late(&i915->drm, false);
		if (ret)
			i915_drm_resume(&i915->drm);
	}
	if (ret)
		i915_drm_complete(&i915->drm);
	return ret;
}

int
i915_driver_resume(struct drm_i915_private *i915)
{
	int ret = i915_driver_resume_switcheroo(i915);

	i915_drm_complete(&i915->drm);
	return ret;
}
