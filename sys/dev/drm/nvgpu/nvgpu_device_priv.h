/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

#ifndef _NVGPU_DEVICE_PRIV_H_
#define _NVGPU_DEVICE_PRIV_H_

#include "nvgpu_device.h"
#include "nvgpu_chip.h"
#include <sys/thread.h>

/*
 * Physical GPU root.  Owned by PCI attach and borrowed by DRM, GSP, display,
 * interrupt, and per-open process state while detach is excluded.
 */
struct nvgpu_device {
	device_t dev;
	const struct nvgpu_pci_device *pci_device;
	const struct nvgpu_chip_config *chip;
	int bar_rid[NVGPU_NUM_BARS];
	struct resource *bar_res[NVGPU_NUM_BARS];
	struct thread *boot_td;
	struct lwkt_token boot_token;
	bool boot_stop_requested;
	struct timespec boot_started;
	int boot_result;
	uint32_t boot_phase;
	uint32_t boot0;
	struct nvgsp_state *gsp;
	struct nvgpu_intr_state *intr;
	struct pci_dev *drm_pdev;
	struct drm_device *drm_dev;
	struct nvgpu_ttm *ttm;
	struct nvgpu_display *display;
	struct nvdrm_kms *kms;
	struct nvgpu_unload_state *unload;
	uint32_t channel_limit;
	volatile u_int channel_used;
};

#endif
