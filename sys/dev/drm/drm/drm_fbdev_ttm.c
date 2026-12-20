// SPDX-License-Identifier: MIT

#include <linux/export.h>
#include <linux/moduleparam.h>
#include <linux/vmalloc.h>

#include <drm/drm_client.h>
#include <drm/drm_crtc_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_fb_helper.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_ttm_helper.h>
#include <drm/drm_print.h>
#include <drm/ttm/ttm_bo.h>

#include <drm/drm_fbdev_ttm.h>


static const struct fb_ops drm_fbdev_ttm_fb_ops = {
	DRM_FB_HELPER_DEFAULT_OPS,
	.fb_debug_enter = drm_fb_helper_debug_enter,
	.fb_debug_leave = drm_fb_helper_debug_leave,
};

static bool
drm_fbdev_ttm_gem_is_ttm(const struct drm_gem_object *gem)
{
	return gem != NULL && gem->funcs != NULL &&
	    gem->funcs->vmap == drm_gem_ttm_vmap;
}

static void
drm_fbdev_ttm_fb_destroy(struct fb_info *info)
{
	struct drm_fb_helper *fb_helper = info->par;
	struct drm_client_buffer *buffer = fb_helper->buffer;
	struct drm_gem_object *gem = buffer->fb->obj[0];

	if (drm_fbdev_ttm_gem_is_ttm(gem)) {
		struct ttm_buffer_object *tbo =
		    container_of(gem, struct ttm_buffer_object, base);

		drm_client_buffer_vunmap(buffer);
		drm_gem_lock(gem);
		ttm_bo_unpin(tbo);
		drm_gem_unlock(gem);
	}
	drm_client_buffer_delete(buffer);
	fb_helper->buffer = NULL;
	fb_helper->fb = NULL;
}

/*
 * Syscons writes asynchronously to info->vaddr without holding the BO
 * reservation lock, so the TTM BO must stay pinned while mapped.
 */
static const struct drm_fb_helper_funcs drm_fbdev_ttm_helper_funcs = {};

/*
 * struct drm_driver
 */

int drm_fbdev_ttm_driver_fbdev_probe(struct drm_fb_helper *fb_helper,
				     struct drm_fb_helper_surface_size *sizes)
{
	struct drm_client_dev *client = &fb_helper->client;
	struct drm_device *dev = fb_helper->dev;
	struct fb_info *info = fb_helper->info;
	struct drm_client_buffer *buffer;
	struct drm_gem_object *gem;
	struct ttm_buffer_object *tbo;
	struct iosys_map map;
	u32 format;
	int ret;

	drm_dbg_kms(dev, "surface width(%d), height(%d) and bpp(%d)\n",
		    sizes->surface_width, sizes->surface_height,
		    sizes->surface_bpp);

	format = drm_driver_legacy_fb_format(dev, sizes->surface_bpp,
					     sizes->surface_depth);
	buffer = drm_client_framebuffer_create(client, sizes->surface_width,
					       sizes->surface_height, format);
	if (IS_ERR(buffer))
		return PTR_ERR(buffer);

	gem = buffer->fb->obj[0];
	if (drm_fbdev_ttm_gem_is_ttm(gem)) {
		tbo = container_of(gem, struct ttm_buffer_object, base);
		drm_gem_lock(gem);
		ttm_bo_pin(tbo);
		drm_gem_unlock(gem);
	} else {
		tbo = NULL;
	}

	ret = drm_client_buffer_vmap(buffer, &map);
	if (ret) {
		if (tbo != NULL) {
			drm_gem_lock(gem);
			ttm_bo_unpin(tbo);
			drm_gem_unlock(gem);
		}
		goto err_drm_client_buffer_delete;
	}

	fb_helper->funcs = &drm_fbdev_ttm_helper_funcs;
	fb_helper->buffer = buffer;
	fb_helper->fb = buffer->fb;

	drm_fb_helper_fill_info(info, fb_helper, sizes);
	info->fbops = drm_fbdev_ttm_fb_ops;
	to_linux_fb_info(info)->fb_destroy = drm_fbdev_ttm_fb_destroy;
	info->vaddr = (vm_offset_t)(map.is_iomem ? map.vaddr_iomem : map.vaddr);
	info->device = dev->dev != NULL ? dev->dev->bsddev : NULL;
	return 0;

err_drm_client_buffer_delete:
	fb_helper->fb = NULL;
	fb_helper->buffer = NULL;
	drm_client_buffer_delete(buffer);
	return ret;
}
EXPORT_SYMBOL(drm_fbdev_ttm_driver_fbdev_probe);
