// SPDX-License-Identifier: MIT

#include <linux/export.h>
#include <linux/fb.h>
#include <linux/vmalloc.h>

#include <drm/drm_drv.h>
#include <drm/drm_fbdev_dma.h>
#include <drm/drm_fb_dma_helper.h>
#include <drm/drm_fb_helper.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_dma_helper.h>

/*
 * struct fb_ops
 */


static const struct fb_ops drm_fbdev_dma_fb_ops = {
	DRM_FB_HELPER_DEFAULT_OPS,
	.fb_debug_enter = drm_fb_helper_debug_enter,
	.fb_debug_leave = drm_fb_helper_debug_leave,
};

static void
drm_fbdev_dma_fb_destroy(struct fb_info *info)
{
	struct drm_fb_helper *helper = info->par;

	drm_client_buffer_delete(helper->buffer);
	helper->buffer = NULL;
	helper->fb = NULL;
}

/* Syscons writes directly to the pinned client mapping. */
static const struct drm_fb_helper_funcs drm_fbdev_dma_helper_funcs = {};

int drm_fbdev_dma_driver_fbdev_probe(struct drm_fb_helper *fb_helper,
				     struct drm_fb_helper_surface_size *sizes)
{
	struct drm_client_dev *client = &fb_helper->client;
	struct drm_device *dev = fb_helper->dev;
	struct fb_info *info = fb_helper->info;
	struct drm_client_buffer *buffer;
	struct drm_framebuffer *fb;
	u32 format;
	struct iosys_map map;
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

	fb = buffer->fb;

	ret = drm_client_buffer_vmap(buffer, &map);
	if (ret) {
		goto err_drm_client_buffer_delete;
	} else if (drm_WARN_ON(dev, map.is_iomem)) {
		ret = -ENODEV; /* I/O memory not supported; use generic emulation */
		goto err_drm_client_buffer_delete;
	}

	fb_helper->funcs = &drm_fbdev_dma_helper_funcs;
	fb_helper->buffer = buffer;
	fb_helper->fb = fb;

	drm_fb_helper_fill_info(info, fb_helper, sizes);

	info->fbops = drm_fbdev_dma_fb_ops;
	to_linux_fb_info(info)->fb_destroy = drm_fbdev_dma_fb_destroy;
	info->vaddr = (vm_offset_t)map.vaddr;
	info->paddr = to_drm_gem_dma_obj(buffer->gem)->dma_addr;
	return 0;

err_drm_client_buffer_delete:
	drm_client_buffer_delete(buffer);
	return ret;
}
EXPORT_SYMBOL(drm_fbdev_dma_driver_fbdev_probe);
