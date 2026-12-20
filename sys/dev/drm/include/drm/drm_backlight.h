/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

#ifndef _DRM_DFLY_BACKLIGHT_H_
#define _DRM_DFLY_BACKLIGHT_H_

#include <drm/drm_connector.h>
#include <drm/drm_property.h>
#include <linux/backlight.h>

static inline void
drm_attach_backlight_property(struct drm_connector *connector,
    struct backlight_device *bd)
{
	struct drm_property *prop;

	if (bd == NULL || connector->backlight_device != NULL)
		return;

	prop = drm_property_create_range(connector->dev, 0, "Backlight", 0,
	    bd->props.max_brightness);
	if (prop != NULL) {
		connector->backlight_device = bd;
		connector->backlight_property = prop;
		drm_object_attach_property(&connector->base, prop,
		    bd->props.brightness);
	}
}

#endif
