/* Public domain. */
#ifndef _DFLY_DRM_MM_H_
#define _DFLY_DRM_MM_H_

#include_next <drm/drm_mm.h>

void drm_mm_replace_node(struct drm_mm_node *, struct drm_mm_node *);

#endif
