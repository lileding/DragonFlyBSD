/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 *
 * DragonFly DRM/KMS shim for the native NVIDIA GPU driver.
 */

#include "nvdrm_kms.h"
#include "nvdrm_file.h"
#include "nvdrm_nouveau_abi.h"
#include "nvgpu_bo.h"
#include "nvgpu_device.h"
#include "nvgpu_debug.h"
#include "nvgpu_display.h"
#include "nvgpu_intr.h"
#include "nvgpu_proc.h"

#include <drm/drm_drv.h>
#include <drm/drm_managed.h>
#include <drm/drm_file.h>
#include <drm/drm_device.h>
#include <drm/drm_atomic.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_vblank.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_gem_atomic_helper.h>
#include "drm_crtc_internal.h"
#include "drm_internal.h"
#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic_uapi.h>
#include <drm/drm_blend.h>
#include <drm/drm_crtc_helper.h>
#include <drm/drm_color_mgmt.h>
#include <drm/drm_edid.h>
#include <drm/drm_eld.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_modeset_helper.h>
#include <drm/drm_plane_helper.h>
#include <linux/err.h>
#include <linux/dma-resv.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <machine/framebuffer.h>
#include <sys/ktr.h>
#include <sys/refcount.h>
#include <sys/spinlock.h>
#include <sys/spinlock2.h>
#include <sys/rman.h>

#ifndef KTR_NVGPU
#define KTR_NVGPU KTR_ALL
#endif

KTR_INFO_MASTER_EXTERN(nvgpu);
KTR_INFO(KTR_NVGPU, nvgpu, kms_commit_stage, 0,
    "kms commit stage state=%p stage=%u", void *state, uint32_t stage);
KTR_INFO(KTR_NVGPU, nvgpu, kms_primary_update, 1,
    "kms primary head=%u win=%u fb=%p event=%p layout=%u dst=%ux%u",
    uint32_t head, uint32_t window, void *fb, void *event,
    uint32_t layout, uint32_t width, uint32_t height);
KTR_INFO(KTR_NVGPU, nvgpu, kms_event_ref, 2,
    "kms event ref head=%u event=%p active=%u ref=%u", uint32_t head,
    void *event, uint32_t active, uint32_t ref);
KTR_INFO(KTR_NVGPU, nvgpu, kms_primary_ready, 3,
    "kms primary ready head=%u win=%u event=%p error=%d", uint32_t head,
    uint32_t window, void *event, int error);
KTR_INFO(KTR_NVGPU, nvgpu, kms_send_event, 5,
    "kms send event head=%u crtc=%p event=%p", uint32_t head, void *crtc, void *event);
KTR_INFO(KTR_NVGPU, nvgpu, kms_vblank, 8,
    "kms vblank head=%u", uint32_t head);
KTR_INFO(KTR_NVGPU, nvgpu, kms_atomic_check, 9,
    "kms atomic check state=%p error=%d connectors=%d", void *state,
    int error, int connectors);
KTR_INFO(KTR_NVGPU, nvgpu, kms_damaged_connector, 10,
    "kms damaged connector index=%d ptr=%p state=%p old=%p new=%p current=%p",
    int index, void *ptr, void *state, void *old_state, void *new_state,
    void *current_state);
KTR_INFO(KTR_NVGPU, nvgpu, kms_head_update, 11,
    "kms head update head=%u view=%u dither=%u input=%ux%u output=%ux%u",
    uint32_t head, uint32_t view, uint32_t dither, uint32_t input_width,
    uint32_t input_height, uint32_t output_width, uint32_t output_height);
KTR_INFO(KTR_NVGPU, nvgpu, kms_head_update_result, 12,
    "kms head update result head=%u error=%d", uint32_t head, int error);
KTR_INFO(KTR_NVGPU, nvgpu, kms_color_update, 13,
    "kms color update head=%u error=%d", uint32_t head, int error);
KTR_INFO(KTR_NVGPU, nvgpu, kms_commit_crtc, 14,
    "kms commit crtc index=%d head=%u active=%u enable=%u modeset=%u event=%p",
    int index, uint32_t head, uint32_t active, uint32_t enable,
    uint32_t modeset, void *event);
KTR_INFO(KTR_NVGPU, nvgpu, kms_custom_commit, 15,
    "kms custom commit state=%p reason=%u nonblock=%u", void *state,
    uint32_t reason, uint32_t nonblock);
KTR_INFO(KTR_NVGPU, nvgpu, kms_queue_flip, 16,
    "kms queue flip head=%u crtc=%p event=%p", uint32_t head,
    void *crtc, void *event);
KTR_INFO(KTR_NVGPU, nvgpu, kms_complete_flip, 17,
    "kms complete flip head=%u crtc=%p event=%p", uint32_t head,
    void *crtc, void *event);

#define NVDRM_KMS_MAX_HEADS 4u
#define NVDRM_KMS_EDID_SIZE 1024u

#ifndef DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D
#define DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(c, s, g, k, h) \
	fourcc_mod_code(NVIDIA, (0x10ULL | ((h) & 0xfULL) | \
	(((k) & 0xffULL) << 12) | (((g) & 0x3ULL) << 20) | \
	(((s) & 0x1ULL) << 22) | (((s) & 0x6ULL) << 25) | \
	(((c) & 0x7ULL) << 23)))
#endif

struct nvdrm_kms {
	struct nvgpu_device *gpu;
	struct drm_device *ddev;
	struct drm_crtc *crtcs[NVDRM_KMS_MAX_HEADS];
	struct fb_info console_fb;
	struct drm_framebuffer *console_scanout;
	struct nvgpu_display_console console;
	struct work_struct console_work;
	struct work_struct hotplug_work;
	volatile u_int work_refs;
	struct lwkt_token console_token;
	struct spinlock event_lock;
	uint32_t hotplug_plug_mask;
	uint32_t hotplug_unplug_mask;
	uint32_t hotplug_dp_irq_mask;
	struct drm_property *dither_mode_property;
	struct drm_property *dither_depth_property;
	struct drm_property *max_bpc_property;
	struct drm_property *underscan_property;
	struct drm_property *underscan_hborder_property;
	struct drm_property *underscan_vborder_property;
	uint32_t head_count;
	bool modeset_ready;
	bool polling;
	bool console_registered;
	bool shutting_down;
};

struct nvdrm_crtc {
	struct drm_crtc base;
	struct nvdrm_kms *kms;
	uint32_t head;
	uint32_t window;
	struct nvgpu_display_head_config current_head_config;
	bool current_head_config_valid;
};

struct nvdrm_connector {
	struct drm_connector base;
	struct nvdrm_kms *kms;
	uint32_t display_id;
	bool has_audio;
	struct drm_display_mode *native_mode;
};

struct nvdrm_connector_state {
	struct drm_connector_state base;
	uint32_t dither_mode;
	uint32_t dither_depth;
	uint32_t max_bpc;
	uint32_t underscan_mode;
	uint32_t underscan_hborder;
	uint32_t underscan_vborder;
};

struct nvdrm_color_config {
	struct nvgpu_display_color_config base;
	struct nvgpu_display_color_lut_entry degamma[NVGPU_DISPLAY_COLOR_LUT_SIZE];
	struct nvgpu_display_color_lut_entry gamma[NVGPU_DISPLAY_COLOR_LUT_SIZE];
};

struct nvdrm_atomic_state {
	struct drm_atomic_state base;
	unsigned int commit_reason;
	struct nvgpu_display_prepared_output *prepared[NVDRM_KMS_MAX_HEADS];
	struct nvgpu_display_head_config head_config[NVDRM_KMS_MAX_HEADS];
	bool head_config_valid[NVDRM_KMS_MAX_HEADS];
	bool head_update_view[NVDRM_KMS_MAX_HEADS];
	bool head_update_dither[NVDRM_KMS_MAX_HEADS];
	struct nvdrm_color_config *color[NVDRM_KMS_MAX_HEADS];
	bool color_update[NVDRM_KMS_MAX_HEADS];
};

struct nvdrm_internal_fb {
	struct drm_framebuffer base;
};

#define to_nvdrm_crtc(crtc) container_of(crtc, struct nvdrm_crtc, base)
#define to_nvdrm_connector(connector) \
	container_of(connector, struct nvdrm_connector, base)
#define to_nvdrm_connector_state(state) \
	container_of(state, struct nvdrm_connector_state, base)
#define to_nvdrm_connector_state_const(state) \
	((const struct nvdrm_connector_state *)(state))
#define to_nvdrm_atomic_state(state) \
	container_of(state, struct nvdrm_atomic_state, base)

static struct drm_framebuffer *nvdrm_kms_create_fb(struct drm_device *ddev,
	struct drm_file *file, const struct drm_format_info *info,
	const struct drm_mode_fb_cmd2 *cmd);
static int nvdrm_kms_check_atomic(struct drm_device *ddev,
	struct drm_atomic_state *state);
static int nvdrm_kms_commit_atomic(struct drm_device *ddev,
	struct drm_atomic_state *state, bool nonblock);
static struct drm_atomic_state *nvdrm_kms_alloc_atomic_state(
	struct drm_device *ddev);
static void nvdrm_kms_clear_atomic_state(struct drm_atomic_state *state);
static void nvdrm_kms_free_atomic_state(struct drm_atomic_state *state);
static void nvdrm_kms_complete_vblank(void *arg, uint32_t head);
static void nvdrm_kms_commit_tail(struct drm_atomic_state *state);
static void nvdrm_kms_run_console_work(struct work_struct *);
static void nvdrm_kms_run_hotplug_work(struct work_struct *);
static void nvdrm_kms_receive_hotplug(void *arg, uint32_t plug_mask,
	uint32_t unplug_mask);
static void nvdrm_kms_receive_dp_irq(void *arg, uint32_t display_id);
static const struct drm_framebuffer_funcs nvdrm_kms_internal_fb_funcs;
static const struct drm_plane_funcs nvdrm_kms_plane_funcs;
static const struct drm_plane_helper_funcs nvdrm_kms_plane_helper_funcs;
static const struct drm_crtc_funcs nvdrm_kms_crtc_funcs;
static const struct drm_crtc_helper_funcs nvdrm_kms_crtc_helper_funcs;
static const struct drm_connector_funcs nvdrm_kms_connector_funcs;
static const struct drm_connector_helper_funcs nvdrm_kms_connector_helper_funcs;
static const struct drm_encoder_funcs nvdrm_kms_encoder_funcs;

static const struct drm_prop_enum_list nvdrm_kms_dither_mode_enum[] = {
	{ NVGPU_DISPLAY_DITHER_MODE_OFF, "off" },
	{ NVGPU_DISPLAY_DITHER_MODE_ON, "on" },
	{ NVGPU_DISPLAY_DITHER_MODE_DYNAMIC_2X2, "dynamic 2x2" },
	{ NVGPU_DISPLAY_DITHER_MODE_STATIC_2X2, "static 2x2" },
	{ NVGPU_DISPLAY_DITHER_MODE_TEMPORAL, "temporal" },
	{ NVGPU_DISPLAY_DITHER_MODE_AUTO, "auto" },
};

static const struct drm_prop_enum_list nvdrm_kms_dither_depth_enum[] = {
	{ NVGPU_DISPLAY_DITHER_DEPTH_6_BPC, "6 bpc" },
	{ NVGPU_DISPLAY_DITHER_DEPTH_8_BPC, "8 bpc" },
	{ NVGPU_DISPLAY_DITHER_DEPTH_AUTO, "auto" },
};

static const struct drm_prop_enum_list nvdrm_kms_underscan_enum[] = {
	{ NVGPU_DISPLAY_UNDERSCAN_OFF, "off" },
	{ NVGPU_DISPLAY_UNDERSCAN_ON, "on" },
	{ NVGPU_DISPLAY_UNDERSCAN_AUTO, "auto" },
};

static const uint32_t nvdrm_kms_primary_formats[] = {
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_XBGR8888,
	DRM_FORMAT_ABGR8888,
	DRM_FORMAT_RGB565,
	DRM_FORMAT_XRGB1555,
	DRM_FORMAT_ARGB1555,
	DRM_FORMAT_XRGB2101010,
	DRM_FORMAT_ARGB2101010,
	DRM_FORMAT_XBGR2101010,
	DRM_FORMAT_ABGR2101010,
};

static const uint32_t nvdrm_kms_cursor_formats[] = {
	DRM_FORMAT_ARGB8888,
};

static const uint64_t nvdrm_kms_primary_modifiers[] = {
	DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, 2, 0x06, 0),
	DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, 2, 0x06, 1),
	DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, 2, 0x06, 2),
	DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, 2, 0x06, 3),
	DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, 2, 0x06, 4),
	DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, 2, 0x06, 5),
	DRM_FORMAT_MOD_LINEAR,
	DRM_FORMAT_MOD_INVALID,
};

static const uint64_t nvdrm_kms_cursor_modifiers[] = {
	DRM_FORMAT_MOD_LINEAR,
	DRM_FORMAT_MOD_INVALID,
};

static const struct drm_mode_config_funcs nvdrm_kms_mode_config_funcs = {
	.fb_create = nvdrm_kms_create_fb,
	.atomic_check = nvdrm_kms_check_atomic,
	.atomic_commit = nvdrm_kms_commit_atomic,
	.atomic_state_alloc = nvdrm_kms_alloc_atomic_state,
	.atomic_state_clear = nvdrm_kms_clear_atomic_state,
	.atomic_state_free = nvdrm_kms_free_atomic_state,
};

static const struct nvgpu_display_event_ops nvdrm_kms_event_ops = {
	.vblank = nvdrm_kms_complete_vblank,
	.hotplug = nvdrm_kms_receive_hotplug,
	.dp_irq = nvdrm_kms_receive_dp_irq,
};

static const struct drm_mode_config_helper_funcs nvdrm_kms_helper_funcs = {
	.atomic_commit_tail = nvdrm_kms_commit_tail,
};

int
nvdrm_kms_create_dumb(struct drm_file *file, struct drm_device *ddev,
    struct drm_mode_create_dumb *args)
{
	struct nvgpu_bo_create_args create_args = { 0 };
	struct nvgpu_bo_info info = { 0 };
	struct nvdrm_file *nvfile;
	struct nvgpu_proc *proc;
	uint64_t pitch;
	uint64_t size;
	int error;

	(void)ddev;
	if (file == NULL || args == NULL || args->flags != 0)
		return (-EINVAL);
	nvfile = nvdrm_file_from_drm(file);
	proc = nvdrm_file_get_proc(nvfile);
	if (proc == NULL)
		return (-ENODEV);

	pitch = roundup2((uint64_t)args->width * howmany(args->bpp, 8), 64);
	if (pitch == 0 || pitch > UINT32_MAX ||
	    args->height > UINT64_MAX / pitch)
		return (-EINVAL);
	size = pitch * args->height;
	if (size == 0 || size > UINT64_MAX - PAGE_MASK)
		return (-EINVAL);
	size = roundup2(size, PAGE_SIZE);

	create_args.size = size;
	create_args.domain = NOUVEAU_GEM_DOMAIN_VRAM |
	    NOUVEAU_GEM_DOMAIN_MAPPABLE;
	error = nvgpu_proc_create_bo_handle(proc, file, &create_args, &info);
	if (error != 0)
		return (error > 0 ? -error : error);

	args->handle = info.handle;
	args->pitch = (uint32_t)pitch;
	args->size = info.size;
	return (0);
}

int
nvdrm_kms_get_dumb_map_offset(struct drm_file *file,
    struct drm_device *ddev, uint32_t handle, uint64_t *offset)
{
	struct drm_gem_object *obj;
	struct nvgpu_bo *bo;
	int error;

	(void)ddev;
	if (file == NULL || offset == NULL)
		return (-EINVAL);
	obj = drm_gem_object_lookup(file, handle);
	if (obj == NULL)
		return (-ENOENT);
	if (obj->import_attach != NULL) {
		error = -EINVAL;
		goto done;
	}

	bo = nvgpu_bo_from_gem(obj);
	if (!bo->ttm_backed)
		error = -ENODEV;
	else if (!nvgpu_bo_cpu_mappable(bo))
		error = -ENXIO;
	else {
		*offset = nvgpu_bo_get_mmap_handle(bo);
		error = *offset != 0 ? 0 : -ENXIO;
	}

done:
	drm_gem_object_put(obj);
	return (error);
}

/* Serialize admission of console callbacks and commits with shutdown. */
static bool
nvdrm_kms_hold(struct nvdrm_kms *kms)
{
	bool live;

	spin_lock(&kms->event_lock);
	live = !kms->shutting_down;
	if (live)
		refcount_acquire(&kms->work_refs);
	spin_unlock(&kms->event_lock);
	return (live);
}

static void
nvdrm_kms_stop_events(struct nvdrm_kms *kms)
{
	lwkt_gettoken(&kms->console_token);
	spin_lock(&kms->event_lock);
	kms->shutting_down = true;
	kms->hotplug_plug_mask = 0;
	kms->hotplug_unplug_mask = 0;
	kms->hotplug_dp_irq_mask = 0;
	spin_unlock(&kms->event_lock);
	lwkt_reltoken(&kms->console_token);

	/* Join submitters before canceling, while vblank IRQs still run. */
	refcount_wait(&kms->work_refs, "nvkms");
	cancel_work_sync(&kms->hotplug_work);
	cancel_work_sync(&kms->console_work);
}

/* Create all DRM objects without changing scanout state. */
int
nvdrm_kms_init(struct nvgpu_device *gpu)
{
	struct drm_device *ddev = nvgpu_device_get_drm_dev(gpu);
	struct nvdrm_kms *kms;
	uint32_t output_mask;
	uint32_t crtc_mask;
	uint32_t head;
	uint32_t id;
	int error;

	if (ddev == NULL)
		return (ENODEV);
	if (nvgpu_device_get_kms(gpu) != NULL)
		return (0);
	kms = drmm_kzalloc(ddev, sizeof(*kms), GFP_KERNEL);
	if (kms == NULL)
		return (ENOMEM);
	kms->gpu = gpu;
	kms->ddev = ddev;
	lwkt_token_init(&kms->console_token, "nvdrmconsole");
	spin_init(&kms->event_lock, "nvdrm kms");
	INIT_WORK(&kms->console_work, nvdrm_kms_run_console_work);
	INIT_WORK(&kms->hotplug_work, nvdrm_kms_run_hotplug_work);
	kms->head_count = MIN(nvgpu_display_get_head_count(gpu),
	    NVDRM_KMS_MAX_HEADS);
	nvgpu_device_set_kms(gpu, kms);

	error = drmm_mode_config_init(ddev);
	if (error != 0)
		goto fail;
	ddev->mode_config.min_width = 1;
	ddev->mode_config.min_height = 1;
	ddev->mode_config.max_width = 16384;
	ddev->mode_config.max_height = 16384;
	ddev->mode_config.cursor_width = 256;
	ddev->mode_config.cursor_height = 256;
	ddev->mode_config.preferred_depth = 24;
	ddev->mode_config.prefer_shadow = 1;
	ddev->mode_config.quirk_addfb_prefer_xbgr_30bpp = true;
	ddev->mode_config.normalize_zpos = true;
	ddev->mode_config.funcs = &nvdrm_kms_mode_config_funcs;
	ddev->mode_config.helper_private = &nvdrm_kms_helper_funcs;
	kms->dither_mode_property = drm_property_create_enum(ddev, 0,
	    "dithering mode", nvdrm_kms_dither_mode_enum,
	    nitems(nvdrm_kms_dither_mode_enum));
	kms->dither_depth_property = drm_property_create_enum(ddev, 0,
	    "dithering depth", nvdrm_kms_dither_depth_enum,
	    nitems(nvdrm_kms_dither_depth_enum));
	kms->max_bpc_property = drm_property_create_range(ddev, 0,
	    "max bpc", 8, 8);
	kms->underscan_property = drm_property_create_enum(ddev, 0,
	    "underscan", nvdrm_kms_underscan_enum,
	    nitems(nvdrm_kms_underscan_enum));
	kms->underscan_hborder_property = drm_property_create_range(ddev, 0,
	    "underscan hborder", 0, 128);
	kms->underscan_vborder_property = drm_property_create_range(ddev, 0,
	    "underscan vborder", 0, 128);
	if (kms->dither_mode_property == NULL ||
	    kms->dither_depth_property == NULL || kms->max_bpc_property == NULL ||
	    kms->underscan_property == NULL ||
	    kms->underscan_hborder_property == NULL ||
	    kms->underscan_vborder_property == NULL) {
		error = ENOMEM;
		goto fail;
	}

	for (head = 0; head < kms->head_count; head++) {
		struct drm_plane *primary;
		struct drm_plane *cursor;
		struct nvdrm_crtc *nvcrtc;

		primary = kzalloc(sizeof(*primary), GFP_KERNEL);
		cursor = kzalloc(sizeof(*cursor), GFP_KERNEL);
		nvcrtc = kzalloc(sizeof(*nvcrtc), GFP_KERNEL);
		if (primary == NULL || cursor == NULL || nvcrtc == NULL) {
			kfree(primary);
			kfree(cursor);
			kfree(nvcrtc);
			error = ENOMEM;
			goto fail;
		}
		nvcrtc->kms = kms;
		nvcrtc->head = head;
		nvcrtc->window = head;
		error = drm_universal_plane_init(ddev, primary, 1u << head,
		    &nvdrm_kms_plane_funcs, nvdrm_kms_primary_formats,
		    nitems(nvdrm_kms_primary_formats), nvdrm_kms_primary_modifiers,
		    DRM_PLANE_TYPE_PRIMARY, NULL);
		if (error != 0) {
			kfree(primary);
			kfree(cursor);
			kfree(nvcrtc);
			goto fail;
		}
		drm_plane_helper_add(primary, &nvdrm_kms_plane_helper_funcs);
		error = drm_universal_plane_init(ddev, cursor, 1u << head,
		    &nvdrm_kms_plane_funcs, nvdrm_kms_cursor_formats,
		    nitems(nvdrm_kms_cursor_formats), nvdrm_kms_cursor_modifiers,
		    DRM_PLANE_TYPE_CURSOR, NULL);
		if (error != 0) {
			drm_plane_cleanup(primary);
			kfree(primary);
			kfree(cursor);
			kfree(nvcrtc);
			goto fail;
		}
		drm_plane_helper_add(cursor, &nvdrm_kms_plane_helper_funcs);
		error = drm_crtc_init_with_planes(ddev, &nvcrtc->base, primary,
		    cursor, &nvdrm_kms_crtc_funcs, NULL);
		if (error != 0) {
			drm_plane_cleanup(primary);
			drm_plane_cleanup(cursor);
			kfree(primary);
			kfree(cursor);
			kfree(nvcrtc);
			goto fail;
		}
		drm_crtc_helper_add(&nvcrtc->base, &nvdrm_kms_crtc_helper_funcs);
		error = drm_mode_crtc_set_gamma_size(&nvcrtc->base, 256);
		if (error != 0) {
			drm_crtc_cleanup(&nvcrtc->base);
			drm_plane_cleanup(primary);
			drm_plane_cleanup(cursor);
			kfree(primary);
			kfree(cursor);
			kfree(nvcrtc);
			goto fail;
		}
		drm_crtc_enable_color_mgmt(&nvcrtc->base,
		    NVGPU_DISPLAY_COLOR_LUT_SIZE, true,
		    NVGPU_DISPLAY_COLOR_LUT_SIZE);
		kms->crtcs[head] = &nvcrtc->base;
	}
	crtc_mask = kms->head_count == 32 ? UINT32_MAX :
	    (1u << kms->head_count) - 1u;
	output_mask = nvgpu_display_get_output_mask(gpu);
	for (id = 0; id < 32; id++) {
		struct nvgpu_display_output_info info;
		struct nvdrm_connector *connector;
		struct drm_encoder *encoder;
		uint32_t display_id = 1u << id;
		int connector_type;
		int encoder_type;

		if ((output_mask & display_id) == 0)
			continue;
		error = nvgpu_display_get_output(gpu, display_id, &info);
		if (error != 0)
			goto fail;
		connector = kzalloc(sizeof(*connector), GFP_KERNEL);
		encoder = kzalloc(sizeof(*encoder), GFP_KERNEL);
		if (connector == NULL || encoder == NULL) {
			kfree(connector);
			kfree(encoder);
			error = ENOMEM;
			goto fail;
		}
		connector->kms = kms;
		connector->display_id = display_id;
		switch (info.connector_type) {
		case NVGPU_DISPLAY_CONNECTOR_VGA:
		case NVGPU_DISPLAY_CONNECTOR_POD_VGA:
		case NVGPU_DISPLAY_CONNECTOR_DOCK_VGA_0:
		case NVGPU_DISPLAY_CONNECTOR_DOCK_VGA_1:
			connector_type = DRM_MODE_CONNECTOR_VGA;
			break;
		case NVGPU_DISPLAY_CONNECTOR_DVI_A:
			connector_type = DRM_MODE_CONNECTOR_DVIA;
			break;
		case NVGPU_DISPLAY_CONNECTOR_DVI_I_TV_0:
		case NVGPU_DISPLAY_CONNECTOR_DVI_I_TV_1:
		case NVGPU_DISPLAY_CONNECTOR_DVI_I_TV_2:
		case NVGPU_DISPLAY_CONNECTOR_DVI_I:
		case NVGPU_DISPLAY_CONNECTOR_DMS59_0:
		case NVGPU_DISPLAY_CONNECTOR_DMS59_1:
		case NVGPU_DISPLAY_CONNECTOR_DOCK_DVI_I_0:
		case NVGPU_DISPLAY_CONNECTOR_DOCK_DVI_I_1:
			connector_type = DRM_MODE_CONNECTOR_DVII;
			break;
		case NVGPU_DISPLAY_CONNECTOR_DVI_D:
		case NVGPU_DISPLAY_CONNECTOR_DVI_ADC:
		case NVGPU_DISPLAY_CONNECTOR_TMDS:
		case NVGPU_DISPLAY_CONNECTOR_DOCK_DVI_D_0:
		case NVGPU_DISPLAY_CONNECTOR_DOCK_DVI_D_1:
			connector_type = DRM_MODE_CONNECTOR_DVID;
			break;
		case NVGPU_DISPLAY_CONNECTOR_LVDS:
		case NVGPU_DISPLAY_CONNECTOR_LVDS_SPWG:
		case NVGPU_DISPLAY_CONNECTOR_LVDS_REM:
		case NVGPU_DISPLAY_CONNECTOR_LVDS_SPWG_REM:
			connector_type = DRM_MODE_CONNECTOR_LVDS;
			break;
		case NVGPU_DISPLAY_CONNECTOR_EDP:
			connector_type = DRM_MODE_CONNECTOR_eDP;
			break;
		case NVGPU_DISPLAY_CONNECTOR_DP:
		case NVGPU_DISPLAY_CONNECTOR_MINI_DP:
		case NVGPU_DISPLAY_CONNECTOR_DOCK_DP_0:
		case NVGPU_DISPLAY_CONNECTOR_DOCK_DP_1:
		case NVGPU_DISPLAY_CONNECTOR_DOCK_MINI_DP_0:
		case NVGPU_DISPLAY_CONNECTOR_DOCK_MINI_DP_1:
		case NVGPU_DISPLAY_CONNECTOR_DMS59_DP_0:
		case NVGPU_DISPLAY_CONNECTOR_DMS59_DP_1:
		case NVGPU_DISPLAY_CONNECTOR_USB_C:
			connector_type = DRM_MODE_CONNECTOR_DisplayPort;
			break;
		case NVGPU_DISPLAY_CONNECTOR_HDMI_C:
			connector_type = DRM_MODE_CONNECTOR_HDMIB;
			break;
		case NVGPU_DISPLAY_CONNECTOR_HDMI_A_0:
		case NVGPU_DISPLAY_CONNECTOR_HDMI_A_1:
			connector_type = DRM_MODE_CONNECTOR_HDMIA;
			break;
		case NVGPU_DISPLAY_CONNECTOR_WFD:
			connector_type = DRM_MODE_CONNECTOR_VIRTUAL;
			break;
		default:
			connector_type = info.protocol == NVGPU_DISPLAY_PROTOCOL_DP ?
			    DRM_MODE_CONNECTOR_DisplayPort : DRM_MODE_CONNECTOR_HDMIA;
			break;
		}
		switch (connector_type) {
		case DRM_MODE_CONNECTOR_VGA:
		case DRM_MODE_CONNECTOR_DVIA:
			encoder_type = DRM_MODE_ENCODER_DAC;
			break;
		case DRM_MODE_CONNECTOR_LVDS:
		case DRM_MODE_CONNECTOR_eDP:
			encoder_type = DRM_MODE_ENCODER_LVDS;
			break;
		case DRM_MODE_CONNECTOR_VIRTUAL:
			encoder_type = DRM_MODE_ENCODER_VIRTUAL;
			break;
		default:
			encoder_type = DRM_MODE_ENCODER_TMDS;
			break;
		}
		error = drm_connector_init(ddev, &connector->base,
		    &nvdrm_kms_connector_funcs,
		    connector_type);
		if (error != 0) {
			kfree(connector);
			kfree(encoder);
			goto fail;
		}
		error = drm_encoder_init(ddev, encoder, &nvdrm_kms_encoder_funcs,
		    encoder_type, NULL);
		if (error != 0) {
			drm_connector_cleanup(&connector->base);
			kfree(connector);
			kfree(encoder);
			goto fail;
		}
		encoder->possible_crtcs = info.possible_heads != 0 ?
		    info.possible_heads & crtc_mask : crtc_mask;
		error = drm_connector_attach_encoder(&connector->base, encoder);
		if (error != 0) {
			drm_encoder_cleanup(encoder);
			drm_connector_cleanup(&connector->base);
			kfree(connector);
			kfree(encoder);
			goto fail;
		}
		connector->base.polled = DRM_CONNECTOR_POLL_HPD;
		connector->base.doublescan_allowed = true;
		connector->base.interlace_allowed =
		    info.protocol == NVGPU_DISPLAY_PROTOCOL_DP &&
		    info.dp_interlace_capable;
		connector->base.stereo_allowed =
		    connector_type == DRM_MODE_CONNECTOR_DisplayPort ||
		    connector_type == DRM_MODE_CONNECTOR_eDP ||
		    connector_type == DRM_MODE_CONNECTOR_HDMIA;
		drm_connector_helper_add(&connector->base,
		    &nvdrm_kms_connector_helper_funcs);
		error = drm_connector_attach_scaling_mode_property(&connector->base,
		    BIT(DRM_MODE_SCALE_NONE) | BIT(DRM_MODE_SCALE_FULLSCREEN) |
		    BIT(DRM_MODE_SCALE_CENTER) | BIT(DRM_MODE_SCALE_ASPECT));
		if (error != 0) {
			drm_encoder_cleanup(encoder);
			drm_connector_cleanup(&connector->base);
			kfree(connector);
			kfree(encoder);
			goto fail;
		}
		drm_object_attach_property(&connector->base.base,
		    kms->dither_mode_property, NVGPU_DISPLAY_DITHER_MODE_AUTO);
		drm_object_attach_property(&connector->base.base,
		    kms->dither_depth_property, NVGPU_DISPLAY_DITHER_DEPTH_AUTO);
		drm_object_attach_property(&connector->base.base,
		    kms->max_bpc_property, 8);
		if (connector_type == DRM_MODE_CONNECTOR_DVID ||
		    connector_type == DRM_MODE_CONNECTOR_DVII ||
		    connector_type == DRM_MODE_CONNECTOR_HDMIA ||
		    connector_type == DRM_MODE_CONNECTOR_DisplayPort) {
			drm_object_attach_property(&connector->base.base,
			    kms->underscan_property, NVGPU_DISPLAY_UNDERSCAN_OFF);
			drm_object_attach_property(&connector->base.base,
			    kms->underscan_hborder_property, 0);
			drm_object_attach_property(&connector->base.base,
			    kms->underscan_vborder_property, 0);
		}
	}
	if (kms->head_count != 0) {
		error = drm_vblank_init(ddev, kms->head_count);
		if (error != 0)
			goto fail;
		ddev->vblank_disable_immediate = true;
	}
	drm_mode_config_reset(ddev);
	kms->modeset_ready = true;
	if (output_mask != 0) {
		drm_kms_helper_poll_init(ddev);
		kms->polling = true;
	}
	nvgpu_display_set_event_ops(gpu, &nvdrm_kms_event_ops, kms);
	nvgpu_intr_enable_display_dispatch(gpu);
	nvgpu_log(NVGPU_LOG_INFO, "KMS ready heads=%u outputs=0x%x\n",
	    kms->head_count, output_mask);
	return (0);

fail:
	nvdrm_kms_fini(gpu);
	return (error < 0 ? -error : error);
}

/* Stop KMS producers, disable active heads, then leave object cleanup to drmm. */
void
nvdrm_kms_fini(struct nvgpu_device *gpu)
{
	struct nvdrm_kms *kms = nvgpu_device_get_kms(gpu);

	if (kms == NULL)
		return;
	nvdrm_kms_stop_events(kms);
	if (kms->modeset_ready)
		drm_atomic_helper_shutdown(kms->ddev);
	nvgpu_intr_disable_display_dispatch(gpu);
	nvgpu_display_set_event_ops(gpu, NULL, NULL);
	if (kms->polling)
		drm_kms_helper_poll_fini(kms->ddev);
	if (kms->console_registered) {
		unregister_framebuffer(&kms->console_fb);
		kms->console_registered = false;
	}
	drm_framebuffer_assign(&kms->console_scanout, NULL);
	nvgpu_display_release_console(gpu);
	nvgpu_device_set_kms(gpu, NULL);
	spin_uninit(&kms->event_lock);
	lwkt_token_uninit(&kms->console_token);
}

static void
nvdrm_kms_destroy_fb(struct drm_framebuffer *fb)
{
	if (fb->obj[0] != NULL)
		drm_gem_object_put(fb->obj[0]);
	drm_framebuffer_cleanup(fb);
	kfree(fb);
}

static int
nvdrm_kms_create_fb_handle(struct drm_framebuffer *fb, struct drm_file *file,
    unsigned int *handle)
{
	if (fb->obj[0] == NULL)
		return (-ENODEV);
	return (drm_gem_handle_create(file, fb->obj[0], handle));
}

static int
nvdrm_kms_dirty_fb(struct drm_framebuffer *fb, struct drm_file *file,
    unsigned int flags, unsigned int color, struct drm_clip_rect *clips,
    unsigned int count)
{
	(void)fb;
	(void)file;
	(void)flags;
	(void)color;
	(void)clips;
	(void)count;
	return (0);
}

static const struct drm_framebuffer_funcs nvdrm_kms_fb_funcs = {
	.destroy = nvdrm_kms_destroy_fb,
	.create_handle = nvdrm_kms_create_fb_handle,
	.dirty = nvdrm_kms_dirty_fb,
};

static void
nvdrm_kms_destroy_internal_fb(struct drm_framebuffer *fb)
{
	drm_framebuffer_cleanup(fb);
	kfree(container_of(fb, struct nvdrm_internal_fb, base));
}

static int
nvdrm_kms_create_internal_fb_handle(struct drm_framebuffer *fb,
    struct drm_file *file, unsigned int *handle)
{
	(void)fb;
	(void)file;
	(void)handle;
	return (-ENODEV);
}

static const struct drm_framebuffer_funcs nvdrm_kms_internal_fb_funcs = {
	.destroy = nvdrm_kms_destroy_internal_fb,
	.create_handle = nvdrm_kms_create_internal_fb_handle,
};

static int
nvdrm_kms_console_set_par(struct fb_info *info)
{
	struct nvdrm_kms *kms = info != NULL ? info->par : NULL;

	if (kms == NULL || !kms->console_registered || !nvdrm_kms_hold(kms))
		return (0);
	(void)queue_work(system_unbound_wq, &kms->console_work);
	refcount_release_wakeup(&kms->work_refs);
	return (0);
}

/*
 * Keep the initial reference while userspace scans out another buffer.
 * Legacy clients save this FB ID and use it to restore the CRTC on exit.
 */
static int
nvdrm_kms_create_console_fb(struct nvdrm_kms *kms)
{
	struct drm_mode_fb_cmd2 cmd = { 0 };
	struct nvdrm_internal_fb *internal;
	int error;

	internal = kzalloc(sizeof(*internal), GFP_KERNEL);
	if (internal == NULL)
		return (ENOMEM);
	cmd.width = kms->console.width;
	cmd.height = kms->console.height;
	cmd.pixel_format = DRM_FORMAT_XRGB8888;
	cmd.pitches[0] = kms->console.pitch;
	cmd.modifier[0] = DRM_FORMAT_MOD_LINEAR;
	drm_helper_mode_fill_fb_struct(kms->ddev, &internal->base,
	    drm_format_info(cmd.pixel_format), &cmd);
	error = drm_framebuffer_init(kms->ddev, &internal->base,
	    &nvdrm_kms_internal_fb_funcs);
	if (error != 0) {
		kfree(internal);
		return (error < 0 ? -error : error);
	}
	kms->console_scanout = &internal->base;
	return (0);
}

/* The caller holds master_mutex across the entire modeset. */
static int
nvdrm_kms_restore_console_locked(struct nvgpu_device *gpu)
{
	struct nvdrm_kms *kms = nvgpu_device_get_kms(gpu);
	struct drm_modeset_acquire_ctx ctx;
	struct drm_atomic_state *state;
	struct drm_connector_state *connector_state;
	struct drm_crtc_state *crtc_state;
	struct drm_plane_state *plane_state;
	struct drm_plane_state *cursor_state;
	struct drm_connector *connector = NULL;
	struct drm_connector *candidate;
	struct drm_crtc *crtc = NULL;
	struct drm_crtc *candidate_crtc;
	struct drm_display_mode mode;
	struct resource *bar1;
	void *bar1_base;
	bool force_modeset;
	bool new_console;
	int error;

	if (kms == NULL)
		return (ENODEV);
	lwkt_gettoken(&kms->console_token);
	if (kms->shutting_down) {
		lwkt_reltoken(&kms->console_token);
		return (ENODEV);
	}
	bzero(&mode, sizeof(mode));
	mutex_lock(&kms->ddev->mode_config.mutex);
	list_for_each_entry(candidate, &kms->ddev->mode_config.connector_list,
	    head) {
		candidate->funcs->fill_modes(candidate, 8192, 8192);
		if (candidate->status == connector_status_connected &&
		    !list_empty(&candidate->modes)) {
			connector = candidate;
			mode = *list_first_entry(&candidate->modes,
			    struct drm_display_mode, head);
			break;
		}
	}
	mutex_unlock(&kms->ddev->mode_config.mutex);
	if (connector == NULL) {
		drm_modeset_acquire_init(&ctx, 0);
	disable_retry:
		error = drm_atomic_helper_disable_all(kms->ddev, &ctx);
		if (error == -EDEADLK) {
			drm_modeset_backoff(&ctx);
			goto disable_retry;
		}
		drm_modeset_drop_locks(&ctx);
		drm_modeset_acquire_fini(&ctx);
		goto out;
	}
	list_for_each_entry(candidate_crtc, &kms->ddev->mode_config.crtc_list,
	    head) {
		crtc = candidate_crtc;
		break;
	}
	if (crtc == NULL) {
		error = ENXIO;
		goto out;
	}
	force_modeset = crtc->state == NULL || !crtc->state->active ||
	    !drm_mode_equal(&crtc->state->mode, &mode);

	new_console = kms->console.paddr == 0 ||
	    kms->console.width != (uint32_t)mode.hdisplay ||
	    kms->console.height != (uint32_t)mode.vdisplay;
	if (new_console)
		drm_framebuffer_assign(&kms->console_scanout, NULL);
	if (new_console && kms->console_registered) {
		unregister_framebuffer(&kms->console_fb);
		kms->console_registered = false;
		bzero(&kms->console_fb, sizeof(kms->console_fb));
	}
	error = nvgpu_display_prepare_console(gpu, mode.hdisplay, mode.vdisplay,
	    &kms->console);
	if (error != 0)
		goto out;
	if (kms->console.bar1_gva == 0) {
		error = ENXIO;
		goto out;
	}
	bar1 = nvgpu_device_get_bar(gpu, 1);
	bar1_base = bar1 != NULL ? rman_get_virtual(bar1) : NULL;
	if (bar1 == NULL || bar1_base == NULL ||
	    kms->console.bar1_gva + kms->console.size > rman_get_size(bar1)) {
		error = ENXIO;
		goto out;
	}
	if (new_console)
		bzero((uint8_t *)bar1_base + kms->console.bar1_gva,
		    kms->console.size);

	if (kms->console_scanout == NULL) {
		error = nvdrm_kms_create_console_fb(kms);
		if (error != 0)
			goto out;
	}

	drm_modeset_acquire_init(&ctx, DRM_MODESET_ACQUIRE_INTERRUPTIBLE);
	state = drm_atomic_state_alloc(kms->ddev);
	if (state == NULL) {
		drm_modeset_acquire_fini(&ctx);
		error = ENOMEM;
		goto out;
	}
	state->acquire_ctx = &ctx;
retry:
	connector_state = drm_atomic_get_connector_state(state, connector);
	if (IS_ERR(connector_state)) {
		error = PTR_ERR(connector_state);
		goto commit_out;
	}
	error = drm_atomic_set_crtc_for_connector(connector_state, crtc);
	if (error != 0)
		goto commit_out;
	crtc_state = drm_atomic_get_crtc_state(state, crtc);
	if (IS_ERR(crtc_state)) {
		error = PTR_ERR(crtc_state);
		goto commit_out;
	}
	error = drm_atomic_set_mode_for_crtc(crtc_state, &mode);
	if (error != 0)
		goto commit_out;
	crtc_state->active = true;
	if (force_modeset) {
		crtc_state->mode_changed = true;
		crtc_state->connectors_changed = true;
		crtc_state->active_changed = true;
	}
	crtc_state->color_mgmt_changed =
	    drm_property_replace_blob(&crtc_state->degamma_lut, NULL);
	crtc_state->color_mgmt_changed |=
	    drm_property_replace_blob(&crtc_state->ctm, NULL);
	crtc_state->color_mgmt_changed |=
	    drm_property_replace_blob(&crtc_state->gamma_lut, NULL);

	plane_state = drm_atomic_get_plane_state(state, crtc->primary);
	if (IS_ERR(plane_state)) {
		error = PTR_ERR(plane_state);
		goto commit_out;
	}
	error = drm_atomic_set_crtc_for_plane(plane_state, crtc);
	if (error != 0)
		goto commit_out;
	drm_atomic_set_fb_for_plane(plane_state, kms->console_scanout);
	plane_state->crtc_x = 0;
	plane_state->crtc_y = 0;
	plane_state->crtc_w = mode.hdisplay;
	plane_state->crtc_h = mode.vdisplay;
	plane_state->src_x = 0;
	plane_state->src_y = 0;
	plane_state->src_w = (uint32_t)mode.hdisplay << 16;
	plane_state->src_h = (uint32_t)mode.vdisplay << 16;
	if (crtc->cursor != NULL) {
		cursor_state = drm_atomic_get_plane_state(state, crtc->cursor);
		if (IS_ERR(cursor_state)) {
			error = PTR_ERR(cursor_state);
			goto commit_out;
		}
		error = __drm_atomic_helper_disable_plane(crtc->cursor,
		    cursor_state);
		if (error != 0)
			goto commit_out;
	}
	error = drm_atomic_commit(state);
commit_out:
	if (error == -EDEADLK) {
		drm_atomic_state_clear(state);
		drm_modeset_backoff(&ctx);
		goto retry;
	}
	drm_atomic_state_put(state);
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	if (error != 0) {
		error = error < 0 ? -error : error;
		goto out;
	}

	if (!kms->console_registered) {
		bzero(&kms->console_fb, sizeof(kms->console_fb));
		kms->console_fb.width = kms->console.width;
		kms->console_fb.height = kms->console.height;
		kms->console_fb.stride = kms->console.pitch;
		kms->console_fb.depth = 32;
		kms->console_fb.is_vga_boot_display = 0;
		kms->console_fb.par = kms;
		kms->console_fb.device = nvgpu_device_get_newbus_dev(gpu);
		kms->console_fb.fbops.fb_set_par = nvdrm_kms_console_set_par;
		kms->console_fb.vaddr = (vm_offset_t)((uintptr_t)bar1_base +
		    kms->console.bar1_gva);
		kms->console_fb.paddr = (vm_paddr_t)(rman_get_start(bar1) +
		    kms->console.bar1_gva);
		error = register_framebuffer(&kms->console_fb);
		if (error != 0)
			goto out;
		kms->console_registered = true;
	}
	error = 0;
out:
	lwkt_reltoken(&kms->console_token);
	return (error);
}

/* drm_master_release() and DROP_MASTER both serialize this with takeover. */
void
nvdrm_kms_master_drop(struct drm_device *ddev, struct drm_file *file __unused)
{
	int error;

	if (ddev->unplugged)
		return;
	error = nvdrm_kms_restore_console_locked(ddev->dev_private);
	if (error != 0)
		nvgpu_log(NVGPU_LOG_INFO,
		    "master drop console restore failed error=%d\n", error);
}

int
nvdrm_kms_restore_console(struct nvgpu_device *gpu)
{
	struct drm_device *ddev = nvgpu_device_get_drm_dev(gpu);
	int error;

	if (!drm_master_internal_acquire(ddev))
		return (0);
	error = nvdrm_kms_restore_console_locked(gpu);
	drm_master_internal_release(ddev);
	return (error);
}

static void
nvdrm_kms_run_console_work(struct work_struct *work)
{
	struct nvdrm_kms *kms = container_of(work, struct nvdrm_kms,
	    console_work);

	(void)nvdrm_kms_restore_console(kms->gpu);
}

static void
nvdrm_kms_notify(struct nvdrm_kms *kms, uint32_t plug, uint32_t unplug,
    uint32_t dp_irq)
{
	if (kms == NULL || (plug | unplug | dp_irq) == 0)
		return;
	spin_lock(&kms->event_lock);
	if (kms->shutting_down) {
		spin_unlock(&kms->event_lock);
		return;
	}
	kms->hotplug_plug_mask |= plug;
	kms->hotplug_unplug_mask |= unplug;
	kms->hotplug_dp_irq_mask |= dp_irq;
	refcount_acquire(&kms->work_refs);
	spin_unlock(&kms->event_lock);
	(void)queue_work(system_unbound_wq, &kms->hotplug_work);
	refcount_release_wakeup(&kms->work_refs);
}
