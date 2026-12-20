/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

#ifndef _DRM_OBS_PCI_H_
#define _DRM_OBS_PCI_H_

#include <linux/pci.h>

/* A newbus device identifies both the chipset and the function. */
#define pci_conf_read(pc, tag, reg) pci_read_config((tag), (reg), 4)
#define pci_mapreg_type(pc, tag, reg) \
	(pci_conf_read(pc, tag, reg) & (PCIM_BAR_SPACE | PCIM_BAR_MEM_TYPE))
#define pci_mapreg_info(pc, tag, reg, type, base, size, flags) \
	drm_pci_mapreg_info((tag), (reg), (type), (base), (size), (flags))

/* The imported drivers query memory BARs without bus-space flags. */
static inline int
drm_pci_mapreg_info(device_t dev, int reg, pcireg_t type,
    bus_addr_t *base, bus_size_t *size, int *flags)
{
	struct resource *res;

	if (dev == NULL || reg < PCIR_BAR(0) ||
	    reg >= PCIR_BAR(DEVICE_COUNT_RESOURCE) || (reg & 3) ||
	    !PCI_BAR_MEM(type) || flags != NULL)
		return EINVAL;
	res = drm_pci_bar(dev, (reg - PCIR_BAR(0)) / 4);
	if (res == NULL || !rman_get_start(res) || !rman_get_size(res))
		return ENXIO;
	if (base != NULL)
		*base = rman_get_start(res);
	if (size != NULL)
		*size = rman_get_size(res);
	return 0;
}

#endif
