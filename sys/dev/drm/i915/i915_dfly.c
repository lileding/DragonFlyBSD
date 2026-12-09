/* SPDX-License-Identifier: MIT */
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
#include "i915_vma.h"
#include "display/intel_backlight_regs.h"
#include "display/intel_de.h"
#include "display/intel_display_regs.h"
#include "display/intel_display_rpm.h"
#include "display/intel_display_types.h"
#include "display/intel_fbdev.h"
#include "display/intel_pps_regs.h"
#include "display/skl_universal_plane_regs.h"

/* Optional Tiger Lake console diagnostics. Never force a disabled pipe on. */
static void
i915_console_snapshot(struct drm_i915_private *i915)
{
	struct intel_display *display = i915->display;
	struct drm_connector_list_iter iter;
	struct intel_connector *conn;
	struct intel_crtc *crtc;
	struct ref_tracker *ref;
	struct i915_vma *vma;

	ref = intel_display_rpm_get(display);
	drm_modeset_lock_all(&i915->drm);
	vma = intel_fbdev_vma_pointer(display->fbdev.fbdev);
	if (vma)
		drm_info(&i915->drm, "console GGTT=%#x\n", i915_ggtt_offset(vma));
	drm_connector_list_iter_begin(&i915->drm, &iter);
	for_each_intel_connector_iter(conn, &iter) {
		struct intel_panel *panel = &conn->panel;
		int pwm = panel->backlight.controller;
		int pps;

		if (conn->base.connector_type != DRM_MODE_CONNECTOR_eDP ||
		    !intel_attached_encoder(conn))
			continue;
		pps = intel_attached_dp(conn)->pps.pps_idx;
		drm_info(&i915->drm, "%s connected=%d routed=%d backlight present=%d enabled=%d level=%u/%u\n",
		    conn->base.name, conn->base.status == connector_status_connected,
		    conn->base.state && conn->base.state->crtc != NULL,
		    panel->backlight.present, panel->backlight.enabled,
		    panel->backlight.level, panel->backlight.max);
		if (pps == 0 || pps == 1)
			drm_info(&i915->drm, "PPS%d status=%#x control=%#x\n", pps,
			    intel_de_read(display, PP_STATUS(display, pps)),
			    intel_de_read(display, PP_CONTROL(display, pps)));
		if (pwm <= 1 && panel->backlight.present)
			drm_info(&i915->drm, "PWM%d ctl=%#x duty=%u freq=%u\n", pwm,
			    intel_de_read(display, BXT_BLC_PWM_CTL(pwm)),
			    intel_de_read(display, BXT_BLC_PWM_DUTY(pwm)),
			    intel_de_read(display, BXT_BLC_PWM_FREQ(pwm)));
	}
	drm_connector_list_iter_end(&iter);
	for_each_intel_crtc(&i915->drm, crtc) {
		struct intel_crtc_state *state = to_intel_crtc_state(crtc->base.state);
		enum pipe p = crtc->pipe;
		intel_wakeref_t wf;

		if (!crtc->base.state->active)
			continue;
		drm_info(&i915->drm, "pipe %c pixel=%d clock=%d lanes=%u bpp=%d PSR=%d DSC=%d\n",
		    pipe_name(p), state->hw.adjusted_mode.crtc_clock, state->port_clock,
		    state->lane_count, state->pipe_bpp,
		    state->has_psr, state->dsc.compression_enable);
		with_intel_display_power_if_enabled(display, POWER_DOMAIN_PIPE(p), wf) {
			drm_info(&i915->drm, "pipe %c frame=%u plane=%#x surf=%#x live=%#x stride=%#x\n",
			    pipe_name(p), intel_de_read(display, PIPE_FRMCOUNT_G4X(display, p)),
			    intel_de_read(display, PLANE_CTL(p, PLANE_1)),
			    intel_de_read(display, PLANE_SURF(p, PLANE_1)),
			    intel_de_read(display, PLANE_SURFLIVE(p, PLANE_1)),
			    intel_de_read(display, PLANE_STRIDE(p, PLANE_1)));
			drm_info(&i915->drm, "pipe %c wm0=%#x buf=%#x\n", pipe_name(p),
			    intel_de_read(display, PLANE_WM(p, PLANE_1, 0)),
			    intel_de_read(display, PLANE_BUF_CFG(p, PLANE_1)));
		}
	}
	drm_modeset_unlock_all(&i915->drm);
	intel_display_rpm_put(display, ref);
}

static struct lwkt_token i915_token = LWKT_TOKEN_INITIALIZER(i915_token);
static bool i915_initialized;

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
	int error = 0, trace = 0;

	if (!id)
		return ENXIO;
	lwkt_gettoken(&i915_token);
	if (!i915_initialized) {
		error = i915_init();
		i915_initialized = error == 0;
	}
	lwkt_reltoken(&i915_token);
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
	if (!error && IS_TIGERLAKE(i915) && HAS_DISPLAY(i915->display) &&
	    kgetenv_int("i915.console_trace", &trace) && trace) {
		i915_console_snapshot(i915);
		msleep(100);
		i915_console_snapshot(i915);
	}
	if (!error)
		return 0;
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
MODULE_DEPEND(i915, drm, 1, 1, 1);
MODULE_DEPEND(i915, agp, 1, 1, 1);
