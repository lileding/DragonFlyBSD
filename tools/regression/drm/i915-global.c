/* SPDX-License-Identifier: MIT */
/* Run the same first global state allocation as the initial display commit. */
#include "i915_drv.h"
#include "display/intel_display_core.h"
#include "display/intel_display_types.h"
#include "display/intel_global_state.h"

int probe_i915_global(void);

static struct intel_global_state *
duplicate(struct intel_global_obj *obj)
{
	return kzalloc(sizeof(struct intel_global_state), GFP_KERNEL);
}

static void
destroy(struct intel_global_obj *obj, struct intel_global_state *state)
{
	kfree(state);
}

static const struct intel_global_state_funcs funcs = {
	.atomic_duplicate_state = duplicate,
	.atomic_destroy_state = destroy,
};

int
probe_i915_global(void)
{
	static struct drm_i915_private i915;
	static struct intel_display display;
	static struct intel_crtc crtc;
	static struct intel_atomic_state state;
	struct drm_modeset_acquire_ctx ctx;
	struct intel_global_obj objs[4];
	struct intel_global_state *s;
	int error, i, pass;

	i915.display = &display;
	display.drm = state.base.dev = &i915.drm;
	INIT_LIST_HEAD(&display.global.obj_list);
	INIT_LIST_HEAD(&i915.drm.mode_config.crtc_list);
	list_add(&crtc.base.head, &i915.drm.mode_config.crtc_list);
	drm_modeset_lock_init(&crtc.base.mutex);
	drm_modeset_acquire_init(&ctx, 0);
	state.base.acquire_ctx = &ctx;
	error = drm_modeset_lock(&crtc.base.mutex, &ctx);
	if (error)
		goto out;
	error = EINVAL;
	for (i = 0; i < ARRAY_SIZE(objs); i++) {
		s = duplicate(&objs[i]);
		if (!s)
			goto out;
		intel_atomic_global_obj_init(&display, &objs[i], s, &funcs);
	}
	for (pass = 0; pass < 2; pass++) {
		for (i = 0; i < ARRAY_SIZE(objs); i++) {
			s = intel_atomic_get_global_obj_state(&state, &objs[i]);
			if (IS_ERR_OR_NULL(s) || s->obj != &objs[i] ||
			    s != intel_atomic_get_global_obj_state(&state, &objs[i]) ||
			    state.num_global_objs != i + 1)
				goto out;
		}
		if (intel_atomic_get_old_global_obj_state(&state, &objs[0]) != objs[0].state)
			goto out;
		intel_atomic_clear_global_state(&state);
	}
	error = 0;
out:
	intel_atomic_clear_global_state(&state);
	kfree(state.global_objs);
	intel_atomic_global_obj_cleanup(&display);
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	drm_modeset_lock_fini(&crtc.base.mutex);
	if (!error)
		kprintf("I915GLOBAL PASS first allocation, growth, lookup and reuse\n");
	return error;
}
