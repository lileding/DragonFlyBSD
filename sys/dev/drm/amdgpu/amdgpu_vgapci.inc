/*
 * Copyright 2000 VA Linux Systems, Inc., Sunnyvale, California.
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
 * VA LINUX SYSTEMS AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

/* DragonFly vgapci attachment for amdgpu_drv.c across AMD GPU generations. */
#include <drm/drm_fourcc.h>
#include <drm/drm_phys.h>
#include <linux/acpi.h>
#include <drm/drm_backlight.h>
#include "atombios_encoders.h"

/* Keep drm_softc first for the DRM character-device and IRQ backends. */
struct amdgpu_vgapci_softc {
	struct drm_softc drm;
	struct resource *vram_bar;
	struct resource *doorbell_bar;
	struct resource *mmio_bar;
	int vram_rid;
	int doorbell_rid;
	int mmio_rid;
	vm_paddr_t vram_start;
	vm_paddr_t vram_end;
	bool vram_fictitious;
};

static const struct pci_device_id *
amdgpu_vgapci_match(device_t dev)
{
	const struct pci_device_id *id;
	unsigned long flags;
	uint16_t device;
	size_t i;

	if (amdgpu_modeset == 0 || pci_get_class(dev) != PCIC_DISPLAY)
		return NULL;

	id = linux_pci_match_device(pciidlist, dev);
	if (id == NULL)
		return NULL;

	if (id->device == PCI_ANY_ID) {
		uint8_t subclass = pci_get_subclass(dev);

		if (subclass != PCIS_DISPLAY_VGA &&
		    subclass != PCIS_DISPLAY_OTHER)
			return NULL;
	}

	/* Skip legacy ATI/AMD devices owned by radeon. */
	device = pci_get_device(dev);
	for (i = 0; i < ARRAY_SIZE(amdgpu_unsupported_pciidlist); i++) {
		if (amdgpu_unsupported_pciidlist[i] == device)
			return NULL;
	}

	flags = id->driver_data;
	if ((flags & AMD_EXP_HW_SUPPORT) && !amdgpu_exp_hw_support)
		return NULL;

	switch (flags & AMD_ASIC_MASK) {
	case CHIP_TAHITI:
	case CHIP_PITCAIRN:
	case CHIP_VERDE:
	case CHIP_OLAND:
	case CHIP_HAINAN:
#ifdef CONFIG_DRM_AMDGPU_SI
		if (!amdgpu_si_support)
			return NULL;
		break;
#else
		return NULL;
#endif
	case CHIP_KAVERI:
	case CHIP_BONAIRE:
	case CHIP_HAWAII:
	case CHIP_KABINI:
	case CHIP_MULLINS:
#ifdef CONFIG_DRM_AMDGPU_CIK
		if (!amdgpu_cik_support)
			return NULL;
		break;
#else
		return NULL;
#endif
	default:
		break;
	}

	return id;
}

static int
amdgpu_vgapci_probe(device_t dev)
{
	if (amdgpu_vgapci_match(dev) == NULL)
		return ENXIO;
	device_set_desc(dev, "AMD Radeon Graphics");
	return BUS_PROBE_DEFAULT;
}

static DEFINE_MUTEX(amdgpu_globals_lock);
static unsigned int amdgpu_users;

static int
amdgpu_globals_get(void)
{
	int error = 0;

	mutex_lock(&amdgpu_globals_lock);
	if (amdgpu_users == 0) {
		error = amdgpu_sync_init();
		if (error == 0) {
			error = amdgpu_userq_fence_slab_init();
			if (error)
				amdgpu_sync_fini();
			else
				amdgpu_amdkfd_init();
		}
	}
	if (error == 0)
		amdgpu_users++;
	mutex_unlock(&amdgpu_globals_lock);
	return error;
}

static void
amdgpu_globals_put(void)
{
	mutex_lock(&amdgpu_globals_lock);
	if (--amdgpu_users == 0) {
		amdgpu_acpi_release();
		amdgpu_amdkfd_fini();
		amdgpu_userq_fence_slab_fini();
		amdgpu_sync_fini();
	}
	mutex_unlock(&amdgpu_globals_lock);
}

static int
amdgpu_vgapci_alloc_bars(device_t dev, struct amdgpu_vgapci_softc *sc,
    enum amd_asic_type family)
{
	sc->vram_rid = PCIR_BAR(0);
	sc->vram_bar = bus_alloc_resource_any(dev, SYS_RES_MEMORY,
	    &sc->vram_rid, RF_SHAREABLE);
	if (sc->vram_bar == NULL) {
		device_printf(dev, "missing VRAM BAR 0\n");
		return -ENXIO;
	}

	sc->mmio_rid = (family >= CHIP_BONAIRE) ? PCIR_BAR(5) : PCIR_BAR(2);
	sc->mmio_bar = bus_alloc_resource_any(dev, SYS_RES_MEMORY,
	    &sc->mmio_rid, RF_SHAREABLE);
	if (sc->mmio_bar == NULL) {
		device_printf(dev, "missing MMIO BAR (rid 0x%x)\n",
		    sc->mmio_rid);
		bus_release_resource(dev, SYS_RES_MEMORY, sc->vram_rid,
		    sc->vram_bar);
		sc->vram_bar = NULL;
		return -ENXIO;
	}

	/*
	 * Doorbell BAR 2 is present on CIK+ GPUs; allocate opportunistically
	 * so older or virtualized configurations without BAR 2 do not fail
	 * early here.
	 */
	if (family >= CHIP_BONAIRE) {
		sc->doorbell_rid = PCIR_BAR(2);
		sc->doorbell_bar = bus_alloc_resource_any(dev, SYS_RES_MEMORY,
		    &sc->doorbell_rid, RF_SHAREABLE);
	}

	return 0;
}

static void
amdgpu_vgapci_release_bars(device_t dev, struct amdgpu_vgapci_softc *sc)
{
	if (sc->doorbell_bar != NULL) {
		bus_release_resource(dev, SYS_RES_MEMORY, sc->doorbell_rid,
		    sc->doorbell_bar);
		sc->doorbell_bar = NULL;
	}
	if (sc->mmio_bar != NULL) {
		bus_release_resource(dev, SYS_RES_MEMORY, sc->mmio_rid,
		    sc->mmio_bar);
		sc->mmio_bar = NULL;
	}
	if (sc->vram_bar != NULL) {
		bus_release_resource(dev, SYS_RES_MEMORY, sc->vram_rid,
		    sc->vram_bar);
		sc->vram_bar = NULL;
	}
}

static void
amdgpu_vgapci_init_backlight(struct amdgpu_device *adev)
{
	struct drm_device *dev = &adev->ddev;
	struct drm_connector_list_iter conn_iter;
	struct drm_connector *connector;

	drm_connector_list_iter_begin(dev, &conn_iter);
	drm_for_each_connector_iter(connector, &conn_iter) {
		struct backlight_device *bd = NULL;

		if (connector->registration_state != DRM_CONNECTOR_INITIALIZING)
			continue;

		if (adev->dc_enabled) {
			struct amdgpu_dm_connector *aconnector;

			if (connector->connector_type != DRM_MODE_CONNECTOR_eDP &&
			    connector->connector_type != DRM_MODE_CONNECTOR_LVDS)
				continue;
			aconnector = to_amdgpu_dm_connector(connector);
			if (aconnector->bl_idx >= 0 &&
			    aconnector->bl_idx < AMDGPU_DM_MAX_NUM_EDP) {
				amdgpu_dm_register_backlight_device(aconnector);
				bd = adev->dm.backlight_dev[aconnector->bl_idx];
			}
		} else {
			struct drm_encoder *encoder;

			drm_connector_for_each_possible_encoder(connector,
			    encoder) {
				struct amdgpu_encoder *amdgpu_encoder;
				struct amdgpu_encoder_atom_dig *dig;

				if (!amdgpu_atombios_encoder_is_digital(encoder))
					continue;
				amdgpu_encoder = to_amdgpu_encoder(encoder);
				dig = amdgpu_encoder->enc_priv;
				if (dig != NULL && dig->bl_dev != NULL) {
					bd = dig->bl_dev;
					break;
				}
			}
		}

		drm_attach_backlight_property(connector, bd);
	}
	drm_connector_list_iter_end(&conn_iter);
}

static int
amdgpu_vgapci_attach(device_t dev)
{
	struct amdgpu_vgapci_softc *sc = device_get_softc(dev);
	const struct pci_device_id *id = amdgpu_vgapci_match(dev);
	struct pci_device_id ent;
	struct pci_dev *pdev = NULL;
	struct amdgpu_device *adev;
	enum amd_asic_type family;
	vm_paddr_t vram_start, vram_end;
	unsigned long flags;
	int error, retry = 0;

	if (id == NULL)
		return ENXIO;
	error = amdgpu_globals_get();
	if (error)
		return -error;
	drm_init_pdev(dev, &pdev);
	flags = amdgpu_fix_asic_type(pdev, id->driver_data);
	family = flags & AMD_ASIC_MASK;
	error = pci_enable_device(pdev);
	if (error)
		goto fail;
	error = amdgpu_vgapci_alloc_bars(dev, sc, family);
	if (error)
		goto disable;

	adev = devm_drm_dev_alloc(&pdev->dev, &amdgpu_kms_driver,
	    struct amdgpu_device, ddev);
	if (IS_ERR(adev)) {
		error = PTR_ERR(adev);
		goto release;
	}
	adev->dev = &pdev->dev;
	adev->pdev = pdev;
	adev->ddev.pdev = pdev;
	adev->fb_aper_offset = rman_get_start(sc->vram_bar);
	adev->fb_aper_size = rman_get_size(sc->vram_bar);
	pci_set_drvdata(pdev, &adev->ddev);
	dev_set_drvdata(&pdev->dev, &adev->ddev);
	sc->drm.sc_drm = &adev->ddev;

	if (amdgpu_aspm == -1 && !pcie_aspm_enabled(pdev))
		amdgpu_aspm = 0;

	if (!amdgpu_virtual_display &&
	    !amdgpu_device_asic_has_dc_support(pdev, family))
		adev->ddev.driver_features &= ~DRIVER_ATOMIC;

	pci_set_master(pdev);
	amdgpu_init_debug_options(adev);
	mutex_lock(&amdgpu_globals_lock);
	amdgpu_acpi_detect_device(pdev);
	mutex_unlock(&amdgpu_globals_lock);
	error = amdgpu_driver_load_kms(adev, flags);
	if (error)
		goto put;

	/* The TTM cdev pager needs vm_pages for CPU-visible VRAM PFNs. */
	vram_start = adev->gmc.aper_base;
	vram_end = vram_start + min(adev->gmc.visible_vram_size,
	    adev->gmc.aper_size);
	if (vram_end <= vram_start) {
		error = -ENXIO;
		goto unload;
	}
	error = -vm_phys_fictitious_reg_range(vram_start, vram_end,
	    VM_MEMATTR_WRITE_COMBINING);
	if (error)
		goto unload;
	sc->vram_start = vram_start;
	sc->vram_end = vram_end;
	sc->vram_fictitious = true;

	/* Finish the connector properties before publishing the DRM minors. */
	if (adev->mode_info.mode_config_initialized)
		amdgpu_vgapci_init_backlight(adev);

retry_init:
	error = drm_dev_register(&adev->ddev, flags);
	if (error == -EAGAIN && ++retry <= 3) {
		DRM_INFO("retry init %d\n", retry);
		drm_msleep(5000);
		goto retry_init;
	}
	if (error)
		goto unreg_vram;

	ent = *id;
	ent.driver_data = flags;
	error = amdgpu_xcp_dev_register(adev, &ent);
	if (error)
		goto unreg_drm;

	error = amdgpu_amdkfd_drm_client_create(adev);
	if (error)
		goto unreg_drm;

	if (adev->mode_info.mode_config_initialized &&
	    !list_empty(&adev->ddev.mode_config.connector_list)) {
		const struct drm_format_info *format;

		if (adev->gmc.real_vram_size <= (32 * 1024 * 1024))
			format = drm_format_info(DRM_FORMAT_C8);
		else
			format = NULL;

		drm_client_setup(&adev->ddev, format);
	}
	return 0;

unreg_drm:
	drm_dev_unregister(&adev->ddev);
unreg_vram:
	if (sc->vram_fictitious) {
		vm_phys_fictitious_unreg_range(sc->vram_start, sc->vram_end);
		sc->vram_fictitious = false;
	}
unload:
	amdgpu_driver_unload_kms(&adev->ddev);
put:
	drm_dev_put(&adev->ddev);
	sc->drm.sc_drm = NULL;
	dev_set_drvdata(&pdev->dev, NULL);
release:
	amdgpu_vgapci_release_bars(dev, sc);
disable:
	pci_disable_device(pdev);
fail:
	drm_fini_pdev(&pdev);
	amdgpu_globals_put();
	return -error;
}

static int
amdgpu_vgapci_detach(device_t dev)
{
	return EBUSY;
}

static int
amdgpu_vgapci_shutdown(device_t dev)
{
	struct amdgpu_vgapci_softc *sc = device_get_softc(dev);
	struct amdgpu_device *adev = drm_to_adev(sc->drm.sc_drm);

	if (amdgpu_ras_intr_triggered() || (adev->in_s4 && adev->in_suspend))
		return 0;
	if (!amdgpu_passthrough(adev))
		adev->mp1_state = PP_MP1_STATE_UNLOAD;
	amdgpu_device_ip_suspend(adev);
	adev->mp1_state = PP_MP1_STATE_NONE;
	return 0;
}

static int
amdgpu_vgapci_resume(device_t dev)
{
	struct amdgpu_vgapci_softc *sc = device_get_softc(dev);
	struct drm_device *ddev = sc->drm.sc_drm;
	struct amdgpu_device *adev = drm_to_adev(ddev);
	int error;

	if (!pci_device_is_present(adev->pdev))
		adev->no_hw_access = true;
	error = amdgpu_device_resume(ddev, true);
	adev->in_s3 = false;
	amdgpu_device_complete(ddev);
	return (-error);
}

static int
amdgpu_vgapci_suspend(device_t dev)
{
	struct amdgpu_vgapci_softc *sc = device_get_softc(dev);
	struct drm_device *ddev = sc->drm.sc_drm;
	struct amdgpu_device *adev = drm_to_adev(ddev);
	int error, recovery;

	error = amdgpu_device_prepare(ddev);
	if (error != 0) {
		amdgpu_device_complete(ddev);
		return (-error);
	}
	adev->in_s3 = acpi_target_system_state() == ACPI_STATE_S3;
	error = amdgpu_device_suspend(ddev, true);
	if (error != 0) {
		/* The bus only resumes children that suspended successfully. */
		recovery = amdgpu_vgapci_resume(dev);
		if (recovery)
			device_printf(dev, "suspend rollback failed (%d)\n", recovery);
	}
	return (-error);
}

static device_method_t amdgpu_vgapci_methods[] = {
	DEVMETHOD(device_probe, amdgpu_vgapci_probe),
	DEVMETHOD(device_attach, amdgpu_vgapci_attach),
	DEVMETHOD(device_detach, amdgpu_vgapci_detach),
	DEVMETHOD(device_shutdown, amdgpu_vgapci_shutdown),
	DEVMETHOD(device_suspend, amdgpu_vgapci_suspend),
	DEVMETHOD(device_resume, amdgpu_vgapci_resume),
	DEVMETHOD_END
};

static driver_t amdgpu_vgapci_driver = {
	"drm", amdgpu_vgapci_methods, sizeof(struct amdgpu_vgapci_softc)
};
static devclass_t amdgpu_devclass;

DRIVER_MODULE(amdgpu, vgapci, amdgpu_vgapci_driver, amdgpu_devclass, NULL, NULL);
MODULE_DEPEND(amdgpu, drm, 2, 2, 2);
