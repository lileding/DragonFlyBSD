/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

/* DragonFly build environment for the imported radeon sources. */
#ifndef _RADEON_DFLY_H_
#define _RADEON_DFLY_H_

#include "../kconfig.h"
#include <linux/timer.h>
#include <linux/delay.h>
#include <sys/bus_dma.h>
#include <linux/build_bug.h>
#include <linux/module.h>
#include <linux/stat.h>
#include <linux/sizes.h>
#include <linux/pci.h>
#include <drm/drm_obs_pci.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/rwsem.h>
#include <linux/dma-fence.h>
#include <linux/i2c.h>
#include <linux/err.h>
#include <vm/vm_page2.h>
#include <linux/string_choices.h>
#include <asm/unaligned.h>
#include <asm/cacheflush.h>
#include <asm/cpufeature.h>
#include <linux/ktime.h>
#include <linux/overflow.h>
#include <linux/workqueue.h>
#include <linux/backlight.h>
#include <sys/reboot.h>
#include <machine/cpufunc.h>
#include <machine/inttypes.h>

struct cdev_pager_ops;
extern const struct cdev_pager_ops radeon_gem_vm_ops;

#endif
