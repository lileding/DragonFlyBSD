/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

#ifndef _DFLY_DRM_IOCTL_H_
#define _DFLY_DRM_IOCTL_H_

#include_next <drm/drm_ioctl.h>

/* Pass the devfs buffer and its encoded size to a variable-length ioctl. */
#define DRM_IOCTL_VARIABLE_SIZE	(1U << 31)
struct drm_ioctl_payload {
	void *data;
	size_t size;
};

#endif
