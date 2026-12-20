/* Public domain. */

#include <linux/slab.h>
#include <drm/drm_device.h>
#include <drm/drm_print.h>

#include <linux/kernel.h>
#include <linux/iosys-map.h>
#include <drm/drm_gem.h>
#include <drm/ttm/ttm_bo.h>

#include <drm/drm_gem_ttm_helper.h>

int
drm_gem_ttm_dumb_map_offset(struct drm_file *filp, struct drm_device *dev,
    uint32_t handle, uint64_t *offset_p)
{
	return drm_gem_dumb_map_offset(filp, dev, handle, offset_p);
}

int
drm_gem_ttm_vmap(struct drm_gem_object *obj, struct iosys_map *ism)
{
	struct ttm_buffer_object *tbo =
	    container_of(obj, struct ttm_buffer_object, base);

	return ttm_bo_vmap(tbo, ism);
}

void
drm_gem_ttm_vunmap(struct drm_gem_object *obj, struct iosys_map *ism)
{
	struct ttm_buffer_object *tbo =
	    container_of(obj, struct ttm_buffer_object, base);

	ttm_bo_vunmap(tbo, ism);
}
