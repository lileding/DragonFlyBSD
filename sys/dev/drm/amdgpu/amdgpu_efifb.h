/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

#ifndef _AMDGPU_DFLY_EFIFB_H_
#define _AMDGPU_DFLY_EFIFB_H_

#include <machine/framebuffer.h>
#include <linux/overflow.h>
#include "amdgpu.h"

static inline u64
amdgpu_efifb_end(u64 base, u64 limit, u64 addr, u64 bytes)
{
	if (!base || addr < base ||
	    range_overflows_t(u64, addr - base, bytes, limit))
		return 0;
	return addr - base + bytes;
}

/*
 * TTM reserves a prefix of VRAM.  Include the offset of the firmware
 * scanout and the padding at the end of each row.  pc64 supplies a byte
 * stride and a CPU physical address, not a GPU virtual address.
 */
static inline u64
amdgpu_efifb_stolen(const struct amdgpu_device *adev, const struct fb_info *fb)
{
	u64 bytes = (u64)fb->stride * fb->height;
	u64 end;

	if (!fb->is_vga_boot_display || !bytes || !fb->width ||
	    (fb->depth != 24 && fb->depth != 32) ||
	    fb->stride < fb->width * (fb->depth / 8) ||
	    range_overflows_t(u64, fb->paddr, bytes, U64_MAX))
		return 0;

	end = amdgpu_efifb_end(adev->fb_aper_offset, adev->fb_aper_size,
	    fb->paddr, bytes);
	/* On APUs the memory controller may expose VRAM directly as well. */
	if (!end && (adev->flags & AMD_IS_APU))
		end = amdgpu_efifb_end(adev->gmc.aper_base, adev->gmc.aper_size,
		    fb->paddr, bytes);
	return end <= adev->gmc.real_vram_size ? end : 0;
}

#endif
