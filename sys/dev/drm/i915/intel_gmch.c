// SPDX-License-Identifier: MIT
/*
 * Copyright © 2023 Intel Corporation
 */

#include <linux/pci.h>
#include <linux/pnp.h>
#include <linux/vgaarb.h>

#include <drm/drm_managed.h>
#include <drm/intel/i915_drm.h>

#include "display/intel_display_core.h" /* FIXME */

#include "i915_drv.h"
#include "soc/intel_gmch.h"
#include "intel_pci_config.h"

int intel_gmch_bridge_setup(struct drm_i915_private *i915)
{
	struct pci_dev *bridge;
	device_t dev;

	if (i915->gmch.pdev)
		return 0;

	dev = pci_find_dbsf(pci_get_domain(i915->drm.pdev->dev.bsddev), 0, 0, 0);
	if (!dev) {
		drm_err(&i915->drm, "bridge device not found\n");
		return -EIO;
	}
	bridge = drmm_kzalloc(&i915->drm, sizeof(*bridge), GFP_KERNEL);
	if (!bridge)
		return -ENOMEM;
	bridge->dev.bsddev = dev;
	bridge->tag = dev;
	i915->gmch.pdev = bridge;
	return 0;
}

static int mchbar_reg(struct drm_i915_private *i915)
{
	return GRAPHICS_VER(i915) >= 4 ? MCHBAR_I965 : MCHBAR_I915;
}

/* Allocate space for the MCH regs if needed, return nonzero on error */
static int
intel_alloc_mchbar_resource(struct drm_i915_private *i915)
{
	device_t dev = i915->gmch.pdev->dev.bsddev;
	device_t bus = device_get_parent(device_get_parent(dev));

	/* Use the same host bridge resource path as DragonFly's i915. */
	i915->gmch.mch_rid = 0x100;
	i915->gmch.mch_res = BUS_ALLOC_RESOURCE(bus, dev, SYS_RES_MEMORY,
	    &i915->gmch.mch_rid, 0, ~0UL, MCHBAR_SIZE,
	    RF_ACTIVE | RF_ALIGNMENT_LOG2(ilog2(MCHBAR_SIZE)), -1);
	if (!i915->gmch.mch_res)
		return -ENOMEM;

	if (GRAPHICS_VER(i915) >= 4)
		pci_write_config_dword(i915->gmch.pdev, mchbar_reg(i915) + 4,
				       upper_32_bits(rman_get_start(i915->gmch.mch_res)));

	pci_write_config_dword(i915->gmch.pdev, mchbar_reg(i915),
			       lower_32_bits(rman_get_start(i915->gmch.mch_res)));
	return 0;
}

/* Setup MCHBAR if possible, return true if we should disable it again */
void intel_gmch_bar_setup(struct drm_i915_private *i915)
{
	u32 temp;
	bool enabled;

	if (IS_VALLEYVIEW(i915) || IS_CHERRYVIEW(i915))
		return;

	i915->gmch.mchbar_need_disable = false;

	if (IS_I915G(i915) || IS_I915GM(i915)) {
		pci_read_config_dword(i915->gmch.pdev, DEVEN, &temp);
		enabled = !!(temp & DEVEN_MCHBAR_EN);
	} else {
		pci_read_config_dword(i915->gmch.pdev, mchbar_reg(i915), &temp);
		enabled = temp & 1;
	}

	/* If it's already enabled, don't have to do anything */
	if (enabled)
		return;

	if (intel_alloc_mchbar_resource(i915))
		return;

	i915->gmch.mchbar_need_disable = true;

	/* Space is allocated or reserved, so enable it. */
	if (IS_I915G(i915) || IS_I915GM(i915)) {
		pci_write_config_dword(i915->gmch.pdev, DEVEN,
				       temp | DEVEN_MCHBAR_EN);
	} else {
		pci_read_config_dword(i915->gmch.pdev, mchbar_reg(i915), &temp);
		pci_write_config_dword(i915->gmch.pdev, mchbar_reg(i915), temp | 1);
	}
}

void intel_gmch_bar_teardown(struct drm_i915_private *i915)
{
	if (i915->gmch.mchbar_need_disable) {
		if (IS_I915G(i915) || IS_I915GM(i915)) {
			u32 deven_val;

			pci_read_config_dword(i915->gmch.pdev, DEVEN,
					      &deven_val);
			deven_val &= ~DEVEN_MCHBAR_EN;
			pci_write_config_dword(i915->gmch.pdev, DEVEN,
					       deven_val);
		} else {
			u32 mchbar_val;

			pci_read_config_dword(i915->gmch.pdev, mchbar_reg(i915),
					      &mchbar_val);
			mchbar_val &= ~1;
			pci_write_config_dword(i915->gmch.pdev, mchbar_reg(i915),
					       mchbar_val);
		}
	}

	if (i915->gmch.mch_res) {
		device_t dev = i915->gmch.pdev->dev.bsddev;
		device_t bus = device_get_parent(device_get_parent(dev));

		BUS_DEACTIVATE_RESOURCE(bus, dev, SYS_RES_MEMORY,
		    i915->gmch.mch_rid, i915->gmch.mch_res);
		BUS_RELEASE_RESOURCE(bus, dev, SYS_RES_MEMORY,
		    i915->gmch.mch_rid, i915->gmch.mch_res);
		i915->gmch.mch_res = NULL;
	}
}

int intel_gmch_vga_set_state(struct drm_i915_private *i915, bool enable_decode)
{
	struct intel_display *display = i915->display;
	unsigned int reg = DISPLAY_VER(display) >= 6 ? SNB_GMCH_CTRL : INTEL_GMCH_CTRL;
	u16 gmch_ctrl;

	if (pci_read_config_word(i915->gmch.pdev, reg, &gmch_ctrl)) {
		drm_err(&i915->drm, "failed to read control word\n");
		return -EIO;
	}

	if (!!(gmch_ctrl & INTEL_GMCH_VGA_DISABLE) == !enable_decode)
		return 0;

	if (enable_decode)
		gmch_ctrl &= ~INTEL_GMCH_VGA_DISABLE;
	else
		gmch_ctrl |= INTEL_GMCH_VGA_DISABLE;

	if (pci_write_config_word(i915->gmch.pdev, reg, gmch_ctrl)) {
		drm_err(&i915->drm, "failed to write control word\n");
		return -EIO;
	}

	return 0;
}

unsigned int intel_gmch_vga_set_decode(struct pci_dev *pdev, bool enable_decode)
{
	struct drm_i915_private *i915 = pdev_to_i915(pdev);

	intel_gmch_vga_set_state(i915, enable_decode);

	STUB();
	return 0;
#ifdef notyet
	if (enable_decode)
		return VGA_RSRC_LEGACY_IO | VGA_RSRC_LEGACY_MEM |
		       VGA_RSRC_NORMAL_IO | VGA_RSRC_NORMAL_MEM;
	else
		return VGA_RSRC_NORMAL_IO | VGA_RSRC_NORMAL_MEM;
#endif
}
