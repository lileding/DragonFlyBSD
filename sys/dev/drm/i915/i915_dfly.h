/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

/* DragonFly build environment for the imported i915 sources. */
#ifndef _I915_DFLY_H_
#define _I915_DFLY_H_

#include "../kconfig.h"
#define I915 1
/* Keep globaldata's forward declaration separate from i915's enum pipe. */
#define pipe dfly_pipe
#include <sys/globaldata.h>
#undef pipe

/*
 * i915 uses struct resource for address ranges. Keep the native bus
 * resource tag private to the PCI headers, leaving fields named resource
 * (in particular VMA and TTM members) untouched in the driver.
 */
#define linux_resource resource
#include <linux/ioport.h>
#define resource dfly_resource
#include <linux/pci.h>
#include <drm/drm_obs_pci.h>
#undef resource

#include <linux/build_bug.h>
#include <linux/string_choices.h>
#include <sys/pool.h>
#include <linux/random.h>
#include <linux/interrupt.h>
#include <linux/rculist.h>
#include <linux/seq_file.h>
#include <uvm/uvm_object.h>

struct bsd_device;
struct drm_i915_private;
struct intel_display;
struct intel_runtime_pm;
struct pci_dev;
struct pci_device_id;

/* Without wakeref tracking, get always returns INTEL_WAKEREF_DEF. */
#if !IS_ENABLED(CONFIG_DRM_I915_DEBUG_RUNTIME_PM)
struct ref_tracker;
struct ref_tracker *intel_runtime_pm_get(struct intel_runtime_pm *)
    __attribute__((returns_nonnull));
#endif

/* OpenBSD's GMD_ID probes read the register BAR through bus_space. */
struct i915_early_regs {
	bus_space_tag_t bst;
	bus_space_handle_t bsh;
};

int i915_init(void);
void i915_error_sysctls(struct bsd_device *, struct drm_i915_private *);
struct intel_display *i915_probe_early(struct drm_i915_private *);
struct drm_i915_private *i915_driver_create(struct pci_dev *pdev,
					   const struct pci_device_id *ent);
int i915_driver_suspend(struct drm_i915_private *i915);
int i915_driver_resume(struct drm_i915_private *i915);
int i915_driver_probe(struct drm_i915_private *i915,
		      const struct pci_device_id *ent);

void intel_init_stolen_res(struct drm_i915_private *);
void intel_runtime_pm_fini(struct intel_runtime_pm *);

struct drm_device;
struct drm_i915_gem_object;
struct drm_i915_gem_mmap;
struct drm_i915_gem_pwrite;

int i915_drm_prepare(struct drm_device *dev);
int i915_drm_suspend(struct drm_device *dev);
int i915_drm_suspend_late(struct drm_device *dev, bool hibernation);
int i915_drm_resume(struct drm_device *dev);
void i915_drm_complete(struct drm_device *dev);
bool i915_dfly_mmap_needs_lmem(struct drm_i915_gem_object *obj);
int i915_dfly_mmap_ioctl_map(struct drm_i915_gem_object *obj,
			     struct drm_i915_gem_mmap *args,
			     vm_size_t size, vm_offset_t *addrp);
int i915_dfly_shmem_pwrite(struct drm_i915_gem_object *obj,
			   const struct drm_i915_gem_pwrite *arg);

/* Both Linux mutexes and spinlock_t use lockmgr in the DRM port. */
#define might_alloc(flags)	might_sleep_if(gfpflags_allow_blocking(flags))


#include <drm/drm_obs_curproc.h>

#endif
