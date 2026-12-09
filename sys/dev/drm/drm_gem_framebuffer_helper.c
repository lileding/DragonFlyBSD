/* Public domain. */

#include <drm/drm_gem.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_modeset_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>

void
drm_gem_fb_destroy(struct drm_framebuffer *fb)
{
	int i;

	for (i = 0; i < 4; i++)
		drm_gem_object_put(fb->obj[i]);
	drm_framebuffer_cleanup(fb);
	kfree(fb);
}

int
drm_gem_fb_create_handle(struct drm_framebuffer *fb, struct drm_file *file,
    unsigned int *handle)
{
	return drm_gem_handle_create(file, fb->obj[0], handle);
}

const struct drm_framebuffer_funcs drm_gem_fb_funcs = {
	.create_handle = drm_gem_fb_create_handle,
	.destroy = drm_gem_fb_destroy,
};

struct drm_framebuffer *
drm_gem_fb_create(struct drm_device *dev, struct drm_file *file,
    const struct drm_format_info *info, const struct drm_mode_fb_cmd2 *cmd)
{
	struct drm_framebuffer *fb;
	struct drm_gem_object *gem_obj;
	u64 min_size;
	int error;

	if (info->num_planes != 1)
		return ERR_PTR(-EINVAL);

	gem_obj = drm_gem_object_lookup(file, cmd->handles[0]);
	if (gem_obj == NULL)
		return ERR_PTR(-ENOENT);

	/* The last row need not include trailing pitch padding. */
	min_size = (u64)(cmd->height - 1) * cmd->pitches[0] +
	    drm_format_info_min_pitch(info, 0, cmd->width) + cmd->offsets[0];
	if (gem_obj->size < min_size) {
		drm_gem_object_put(gem_obj);
		return ERR_PTR(-EINVAL);
	}

	fb = kmalloc(sizeof(*fb), M_DRM, M_ZERO | M_WAITOK);

	drm_helper_mode_fill_fb_struct(dev, fb, info, cmd);
	fb->obj[0] = gem_obj;

	error = drm_framebuffer_init(dev, fb, &drm_gem_fb_funcs);
	if (error != 0)
		goto dealloc;

	return fb;

dealloc:
	kfree(fb);
	drm_gem_object_put(gem_obj);

	return ERR_PTR(error);
}

struct drm_gem_object *
drm_gem_fb_get_obj(struct drm_framebuffer *fb, unsigned int plane)
{
	if (plane < nitems(fb->obj))
		return fb->obj[plane];
	return NULL;
}
