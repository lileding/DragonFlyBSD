/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

#ifndef _I915_OBS_PCH_H_
#define _I915_OBS_PCH_H_

#include <drm/drm_obs_pci.h>

#define PCI_VENDOR_INTEL PCI_VENDOR_ID_INTEL
#define PCI_CLASS_BRIDGE PCIC_BRIDGE
#define PCI_SUBCLASS_BRIDGE_ISA PCIS_BRIDGE_ISA
#define PCI_VENDOR(id) ((u16)(id))
#define PCI_PRODUCT(id) ((u16)((id) >> 16))
#define PCI_CLASS(cl) ((cl) >> 24)
#define PCI_SUBCLASS(cl) (((cl) >> 16) & 0xff)
#define PCI_SUBSYS_ID_REG PCIR_SUBVEND_0

struct pci_attach_args {
	pcireg_t pa_id, pa_class;
	device_t pa_tag;
};

static inline int
drm_obs_find_device(struct pci_attach_args *pa,
    int (*match)(struct pci_attach_args *))
{
	struct pci_devinfo *di;

	STAILQ_FOREACH(di, &pci_devq, pci_links) {
		pa->pa_id = di->cfg.vendor | ((u32)di->cfg.device << 16);
		pa->pa_class = ((u32)di->cfg.baseclass << 24) |
		    (di->cfg.subclass << 16) | (di->cfg.progif << 8) |
		    di->cfg.revid;
		pa->pa_tag = di->cfg.dev;
		if (match(pa))
			return 1;
	}
	return 0;
}

#define pci_find_device(pa, match) drm_obs_find_device((pa), (match))
/* Like OpenBSD, the PCH walk takes no reference or Linux pci_dev. */
#define pci_dev_put(dev) ((void)0)

#endif
