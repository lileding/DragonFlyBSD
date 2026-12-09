#include <linux/anon_inodes.h>
#include <linux/dma-fence-unwrap.h>
#include <linux/eventfd.h>
#include <linux/export.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/sched/signal.h>
#include <linux/sync_file.h>
#include <linux/uaccess.h>

#include <drm/drm.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_print.h>
#include <drm/drm_syncobj.h>
#include <linux/dma-fence-array.h>
#include <drm/drm_utils.h>

#include "drm_internal.h"
#include <sys/kern_syscall.h>
#include <linux/dma-buf.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_prime.h>
#include <sys/conf.h>
#include <sys/device.h>
#include <vm/vm_pager.h>
#include <linux/shmem_fs.h>
#include <drm/ttm/ttm_bo.h>
#include <drm/ttm/ttm_tt.h>
#include <drm/gpu_scheduler.h>
#include <drm/ttm/ttm_device.h>
#include <linux/workqueue.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic_uapi.h>
#include <drm/drm_crtc.h>
#include <drm/drm_encoder.h>
#include <drm/drm_connector.h>
#include <drm/drm_plane.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_modeset_helper_vtables.h>
#define CK(x)                                                                          \
	do {                                                                           \
		if (!(x)) {                                                            \
			kprintf("KMS FAIL %d %s\n", __LINE__, #x);                     \
			return EINVAL;                                                 \
		}                                                                      \
	} while (0)
#define OK(x)                                                                          \
	do {                                                                           \
		int rc = (x);                                                          \
		if (rc) {                                                              \
			kprintf("KMS ERROR %d %s %d\n", __LINE__, #x, rc);             \
			return EINVAL;                                                 \
		}                                                                      \
	} while (0)
static struct device hw;
static struct drm_device *d;
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_modeset_helper.h>
#include <drm/drm_fb_helper.h>
#include <drm/drm_fbdev_ttm.h>
#include <drm/clients/drm_client_setup.h>
#include <drm/drm_ioctl.h>
#include "nvgpu/nvgpu_device_priv.h"
#include "nvgpu/nvgpu_bo.h"
#include "nvgpu/nvgpu_ttm.h"
#include "nvgpu/nvgpu_unload.h"
#include "nvgpu/nvdrm_nouveau_abi.h"

static struct nvgpu_device gpu;
static struct dma_resv vm_resv;

/* Exercise the variable-size dispatch and the real nvgpu GART allocator. */
static int
nvbo_create(struct drm_device *dev, void *data, struct drm_file *file, size_t len)
{
	uint64_t *words = data;
	struct nvgpu_bo_create_args args = {
	    .size = PAGE_SIZE * 2, .domain = NOUVEAU_GEM_DOMAIN_GART};
	struct nvgpu_bo_info info;
	struct nvgpu_bo *bo;
	vm_paddr_t pa;

	if (len == sizeof(*words) && words[0] == 0x1234)
		return 0;
	if (len != 2 * sizeof(*words))
		return -EINVAL;
	OK(nvgpu_bo_create_handle(&gpu, &vm_resv, file, &args, &info));
	OK(nvgpu_bo_lookup(file, info.handle, &bo));
	OK(nvgpu_bo_get_paddr_at(bo, PAGE_SIZE, &pa));
	CK(pa && info.map_handle && info.size == args.size);
	OK(nvgpu_bo_scanout_pin(bo));
	OK(nvgpu_bo_scanout_unpin(bo));
	nvgpu_bo_release(bo);
	words[0] = info.handle;
	words[1] = info.map_handle;
	return 0;
}

static const struct drm_ioctl_desc nvbo_ioctls[] = {
	{.cmd = _IOC(IOC_INOUT, 'd', DRM_COMMAND_BASE, 0),
	    .func_ext = nvbo_create, .flags = DRM_AUTH, .name = "NVBO_CREATE"},
};

static vm_object_t
kms_mmap(struct file *fp, vm_prot_t prot, vm_ooffset_t off, vm_size_t size)
{
	static bool reported;
	vm_object_t vm = drm_gem_mmap(fp, prot, off, size);

	if (vm && !reported) {
		reported = true;
		kprintf("MMAP PASS driver callback and GEM lookup\n");
	}
	return vm;
}

static struct drm_driver drv = {.mmap = kms_mmap,
    .dumb_create = drm_gem_dma_dumb_create,
    .ioctls = nvbo_ioctls, .num_ioctls = ARRAY_SIZE(nvbo_ioctls),
    .driver_features = DRIVER_MODESET | DRIVER_ATOMIC | DRIVER_GEM,
    DRM_FBDEV_TTM_DRIVER_OPS,
    .name = "kmstest",
    .desc = "test"};
static struct drm_plane p;
static struct drm_crtc c;
static struct drm_connector con;
static struct drm_encoder enc;
static struct drm_framebuffer fb[2];
static struct drm_gem_object gem[2];
static struct drm_private_obj priv[2];
static struct drm_private_state *
dup_priv(struct drm_private_obj *o)
{
	struct drm_private_state *st = kzalloc(sizeof(*st), GFP_KERNEL);
	if (st)
		__drm_atomic_helper_private_obj_duplicate_state(o, st);
	return st;
}
static void
free_priv(struct drm_private_obj *o, struct drm_private_state *st)
{
	kfree(st);
}
static const struct drm_private_state_funcs prf = {
    .atomic_duplicate_state = dup_priv, .atomic_destroy_state = free_priv};
static int on, off, updates, dropped, enc_on, enc_off;
static const u32 fmt[] = {DRM_FORMAT_XRGB8888};
static const struct drm_mode_config_funcs mc = {.fb_create = drm_gem_fb_create,
    .atomic_check = drm_atomic_helper_check,
    .atomic_commit = drm_atomic_helper_commit};
#include <drm/drm_vblank.h>
static void
send_flip(struct drm_crtc *cr, struct drm_atomic_state *s)
{
	struct drm_pending_vblank_event *e = cr->state->event;
	if (!e)
		return;
	cr->state->event = NULL;
	lockmgr(&d->event_lock, LK_EXCLUSIVE);
	if (cr->state->active && !drm_crtc_vblank_get(cr))
		drm_crtc_arm_vblank_event(cr, e);
	else
		drm_crtc_send_vblank_event(cr, e);
	lockmgr(&d->event_lock, LK_RELEASE);
}
static void
enable(struct drm_crtc *cr, struct drm_atomic_state *s)
{
	on++;
	drm_crtc_vblank_on(cr);
}
static void
disable(struct drm_crtc *cr, struct drm_atomic_state *s)
{
	off++;
	drm_crtc_vblank_off(cr);
	send_flip(cr, s);
}
static void
eon(struct drm_encoder *e)
{
	enc_on++;
}
static void
eoff(struct drm_encoder *e)
{
	enc_off++;
}
static int scans, errors;
static void
update(struct drm_plane *pl, struct drm_atomic_state *s)
{
	struct drm_framebuffer *active = pl->state->fb;
	updates++;
	if (!active || active == fb || active == fb + 1 ||
	    (d->fb_helper && active == d->fb_helper->fb))
		return;
	struct drm_gem_dma_object *obj = to_drm_gem_dma_obj(active->obj[0]);
	unsigned *pixels = (unsigned *)obj->vaddr;
	for (unsigned k = 0; k < 640 * 480; k++)
		if (pixels[k] !=
		    ((scans ? 0x55000000u ^ ((scans - 1) << 20) : 0x66000000u) ^ k)) {
			errors++;
			break;
		}
	scans++;
}
static int
check_plane(struct drm_plane *pl, struct drm_atomic_state *s)
{
	struct drm_plane_state *ps = drm_atomic_get_new_plane_state(s, pl);
	if (!ps->crtc)
		return 0;
	return drm_atomic_helper_check_plane_state(
	    ps, drm_atomic_get_new_crtc_state(s, ps->crtc), 65536, 65536, false, false);
}
static void
drop(struct drm_framebuffer *f)
{
	dropped++;
	drm_framebuffer_cleanup(f);
	drm_gem_object_release(f->obj[0]);
}
static const struct drm_framebuffer_funcs ff = {.destroy = drop};
static int worker_fb_error;

static void
init_worker_fb(struct work_struct *work)
{
	char name[sizeof(fb[1].comm)];

	if (curproc != NULL) {
		worker_fb_error = EINVAL;
		return;
	}
	strlcpy(name, curthread->td_comm, sizeof(name));
	worker_fb_error = drm_framebuffer_init(d, &fb[1], &ff);
	if (!worker_fb_error && (!name[0] || strcmp(fb[1].comm, name)))
		worker_fb_error = EINVAL;
}

static const struct drm_plane_funcs pf = {.destroy = drm_plane_cleanup,
    .reset = drm_atomic_helper_plane_reset,
    .atomic_duplicate_state = drm_atomic_helper_plane_duplicate_state,
    .atomic_destroy_state = drm_atomic_helper_plane_destroy_state,
    .update_plane = drm_atomic_helper_update_plane,
    .disable_plane = drm_atomic_helper_disable_plane};
static const struct drm_crtc_funcs cf = {.enable_vblank = drm_crtc_vblank_start_timer,
    .disable_vblank = drm_crtc_vblank_cancel_timer,
    .destroy = drm_crtc_cleanup,
    .reset = drm_atomic_helper_crtc_reset,
    .atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
    .atomic_destroy_state = drm_atomic_helper_crtc_destroy_state,
    .set_config = drm_atomic_helper_set_config,
    .page_flip = drm_atomic_helper_page_flip};
static const struct drm_encoder_funcs ef = {.destroy = drm_encoder_cleanup};
#include <drm/drm_client.h>
#include "ed.inc"
static const struct drm_connector_funcs kf = {
    .fill_modes = drm_helper_probe_single_connector_modes,
    .destroy = drm_connector_cleanup,
    .reset = drm_atomic_helper_connector_reset,
    .atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
    .atomic_destroy_state = drm_atomic_helper_connector_destroy_state};
static const struct drm_plane_helper_funcs ph = {
    .atomic_update = update, .atomic_check = check_plane};
static const struct drm_crtc_helper_funcs ch = {
    .atomic_flush = send_flip, .atomic_enable = enable, .atomic_disable = disable};
static const struct drm_encoder_helper_funcs eh = {.enable = eon, .disable = eoff};
static const struct drm_connector_helper_funcs kh = {
    .get_modes = drm_connector_helper_get_modes,
    .detect_ctx = drm_connector_helper_detect_from_ddc};
static struct drm_display_mode mode = {.clock = 25175,
    .hdisplay = 640,
    .hsync_start = 656,
    .hsync_end = 752,
    .htotal = 800,
    .vdisplay = 480,
    .vsync_start = 490,
    .vsync_end = 492,
    .vtotal = 525,
    .type = DRM_MODE_TYPE_DRIVER,
    .name = "640x480"};
static int
clients(void)
{
	struct drm_client_dev cl = {.dev = d, .name = "kmstest"};
	OK(drm_client_modeset_create(&cl));
	for (int i = 0; i < 3; i++) {
		OK(drm_client_modeset_probe(&cl, 0, 0));
		CK(cl.modesets[0].crtc == &c && cl.modesets[0].num_connectors == 1);
		CK(cl.modesets[0].connectors[0] == &con && cl.modesets[0].mode &&
		    cl.modesets[0].mode->hdisplay == 640);
	}
	drm_client_modeset_free(&cl);
	kprintf("KMS PASS client connector discovery and 3 preferred-mode probes\n");
	return 0;
}
static int
submit(int kind)
{
	struct drm_modeset_acquire_ctx ctx;
	struct drm_atomic_state *s;
	struct drm_crtc_state *cs;
	struct drm_plane_state *ps;
	struct drm_connector_state *ks;
	int ret;
	drm_modeset_acquire_init(&ctx, 0);
	s = drm_atomic_state_alloc(d);
	CK(s);
	s->acquire_ctx = &ctx;
	cs = drm_atomic_get_crtc_state(s, &c);
	CK(!IS_ERR(cs));
	ks = drm_atomic_get_connector_state(s, &con);
	CK(!IS_ERR(ks));
	ps = drm_atomic_get_plane_state(s, &p);
	CK(!IS_ERR(ps));
	for (int i = 0; i < 2; i++)
		CK(!IS_ERR(drm_atomic_get_private_obj_state(s, &priv[i])));
	if (kind != 3) {
		OK(drm_atomic_set_mode_for_crtc(cs, kind == 4 ? NULL : &mode));
		cs->active = kind != 4;
		OK(drm_atomic_set_crtc_for_connector(ks, kind == 4 ? NULL : &c));
		OK(drm_atomic_set_crtc_for_plane(ps, kind == 4 ? NULL : &c));
	}
	drm_atomic_set_fb_for_plane(ps, kind == 4 ? NULL : &fb[kind == 3]);
	if (kind != 4) {
		ps->src_x = ps->src_y = ps->crtc_x = ps->crtc_y = 0;
		ps->src_w = (kind == 0 ? 641 : 640) << 16;
		ps->src_h = 480 << 16;
		ps->crtc_w = 640;
		ps->crtc_h = 480;
	}
	ret = kind < 2    ? drm_atomic_check_only(s)
	      : kind == 3 ? drm_atomic_nonblocking_commit(s)
	                  : drm_atomic_commit(s);
	drm_atomic_state_put(s);
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	if (kind == 3)
		flush_workqueue(system_unbound_wq);
	kprintf("KMS submit=%d ret=%d CRTC=%d/%d encoder=%d/%d updates=%d\n", kind, ret,
	    on, off, enc_on, enc_off, updates);
	return ret;
}
#include "drm_crtc_internal.h"
#include <drm/drm_property.h>

static int finish(void);
static int
op(struct dev_open_args *ap)
{
	return 0;
}
static int
io(struct dev_ioctl_args *ap)
{
	static struct lock lock = LOCK_INITIALIZER("kmsfence", 0, 0);
	static const struct dma_fence_ops ops = {0};
	static struct dma_fence *pending;

	if (ap->a_cmd == _IOR('Z', 6, int)) {
		struct sync_file *sf;
		int fd;

		CK(!pending);
		pending = kzalloc(sizeof(*pending), GFP_KERNEL);
		CK(pending);
		dma_fence_init(pending, &ops, &lock, dma_fence_context_alloc(1), 1);
		sf = sync_file_create(pending);
		CK(sf);
		fd = get_unused_fd_flags(O_CLOEXEC);
		CK(fd >= 0);
		fd_install(fd, sf->file);
		*(int *)ap->a_data = fd;
		return 0;
	}
	if (ap->a_cmd == _IO('Z', 7)) {
		CK(pending);
		OK(dma_fence_signal(pending));
		dma_fence_put(pending);
		pending = NULL;
		return 0;
	}
	if (ap->a_cmd == _IOW('Z', 3, int)) {
		struct dma_fence *f = sync_file_get_fence(*(int *)ap->a_data);
		CK(f);
		CK(dma_fence_wait_timeout(f, false, hz) > 0);
		dma_fence_put(f);
		flush_workqueue(system_unbound_wq);
		return 0;
	}
	if (ap->a_cmd == _IOW('Z', 5, int)) {
		int prev = present;
		present = *(int *)ap->a_data;
		bool changed = present ? drm_helper_hpd_irq_event(d)
		                       : drm_connector_helper_hpd_irq_event(&con);
		CK(changed == (prev != present));
		return 0;
	}
	if (ap->a_cmd == _IO('Z', 4))
		return finish();
	return ENOTTY;
}
static struct dev_ops ops = {
    {"kmstest", 0, D_TRACKCLOSE | D_MPSAFE}, .d_open = op, .d_ioctl = io};
static int
test(void)
{
	struct work_struct work;

	kprintf("KMS begin\n");
	hw.bsddev = devclass_get_device(devclass_find("vgapci"), 0);
	CK(hw.bsddev);
	drm_mode_set_crtcinfo(&mode, 0);
	d = drm_dev_alloc(&drv, &hw);
	CK(!IS_ERR_OR_NULL(d));
	gpu.dev = hw.bsddev;
	d->dev_private = &gpu;
	nvgpu_device_set_drm(&gpu, d, NULL);
	dma_resv_init(&vm_resv);
	OK(nvgpu_unload_init(&gpu));
	OK(nvgpu_ttm_init(&gpu, d));
	OK(drmm_mode_config_init(d));
	d->mode_config.funcs = &mc;
	d->mode_config.max_width = 1920;
	d->mode_config.max_height = 1080;
	kprintf("KMS config\n");
	OK(drm_universal_plane_init(
	    d, &p, 1, &pf, fmt, 1, NULL, DRM_PLANE_TYPE_PRIMARY, NULL));
	drm_plane_helper_add(&p, &ph);
	OK(drm_crtc_init_with_planes(d, &c, &p, NULL, &cf, NULL));
	drm_crtc_helper_add(&c, &ch);
	OK(drm_encoder_init(d, &enc, &ef, DRM_MODE_ENCODER_VIRTUAL, NULL));
	enc.possible_crtcs = drm_crtc_mask(&c);
	drm_encoder_helper_add(&enc, &eh);
	aux.drm_dev = d;
	OK(drm_dp_aux_register(&aux));
	OK(drm_connector_init_with_ddc(
	    d, &con, &kf, DRM_MODE_CONNECTOR_DisplayPort, &aux.ddc));
	con.polled = DRM_CONNECTOR_POLL_HPD;
	drm_connector_helper_add(&con, &kh);
	OK(drm_connector_attach_encoder(&con, &enc));
	con.status = connector_status_connected;
	OK(drm_vblank_init(d, 1));
	drm_crtc_vblank_reset(&c);
	drm_mode_config_reset(d);
	CK(p.state && c.state && con.state);
	for (int i = 0; i < 2; i++) {
		drm_atomic_private_obj_init(d, &priv[i],
		    kzalloc(sizeof(struct drm_private_state), GFP_KERNEL), &prf);
		OK(drm_gem_object_init(d, &gem[i], 640 * 480 * 4));
		fb[i].obj[0] = &gem[i];
		fb[i].dev = d;
		fb[i].format = drm_format_info(fmt[0]);
		fb[i].width = 640;
		fb[i].height = 480;
		fb[i].pitches[0] = 2560;
	}
	OK(drm_framebuffer_init(d, &fb[0], &ff));
	INIT_WORK(&work, init_worker_fb);
	CK(schedule_work(&work));
	flush_work(&work);
	OK(worker_fb_error);
	kprintf("FBTHREAD PASS framebuffer creation without curproc\n");
	kprintf("KMS objects plane=%u crtc=%u encoder=%u connector=%u\n", p.base.id,
	    c.base.id, enc.base.id, con.base.id);
	OK(testedid());
	OK(clients());
	CK(submit(0) < 0);
	OK(submit(1));
	CK(!c.state->active && !p.state->fb && !updates && !on);
	OK(submit(2));
	CK(c.state->active && p.state->fb == fb && con.state->best_encoder == &enc &&
	    con.state->crtc == &c && on == 1 && enc_on == 1 && updates == 1);
	OK(submit(3));
	CK(p.state->fb == fb + 1 && updates == 2 && on == 1 && !off);
	OK(submit(4));
	CK(!c.state->active && !p.state->fb);
	OK(drm_dev_register(d, 0));
	drm_kms_helper_poll_init(d);
	CK(make_dev(&ops, 0, 0, 0, 0600, "kmstest") != NULL);
	return 0;
}
static int
console_test(void)
{
	struct drm_fb_helper *helper;
	struct fb_info *info;

	con.force = DRM_FORCE_OFF;
	drm_client_setup(d, NULL);
	helper = d->fb_helper;
	CK(helper && helper->deferred_setup && !helper->info && !helper->fb);
	con.force = DRM_FORCE_UNSPECIFIED;
	OK(drm_fb_helper_hotplug_event(helper));
	CK(!helper->deferred_setup && helper->info && helper->fb);
	kprintf("DEFER PASS no empty console, hotplug retry succeeded\n");
	info = helper->info;
	CK(info->device == hw.bsddev && info->par == helper);
	CK(info->width == 640 && info->height == 480 && info->depth == 32);
	CK(info->stride == helper->fb->pitches[0] && info->vaddr);
	CK(c.state->active && p.state->fb == helper->fb);
	kprintf("SYSCONS PASS fbdev client, mapped console and initial modeset\n");

	drm_fb_helper_set_suspend_unlocked(helper, true);
	CK(!c.state->active);
	drm_fb_helper_set_suspend_unlocked(helper, false);
	CK(c.state->active && p.state->fb == helper->fb);
	for (int i = 0; i < 2; i++) {
		OK(drm_mode_config_helper_suspend(d));
		CK(d->mode_config.suspend_state && helper->client.suspended);
		CK(!c.state->active);
		OK(drm_mode_config_helper_resume(d));
		CK(!d->mode_config.suspend_state && !helper->client.suspended);
		CK(c.state->active && p.state->fb == helper->fb);
	}
	kprintf("DISPLAYPM PASS two atomic suspend/resume cycles\n");
	return 0;
}

static int
finish(void)
{
	kprintf("DUMB scanout frames=%d mismatch=%d\n", scans, errors);
	CK(updates == 20 && scans == 17 && !errors);

	OK(submit(4));
	CK(!c.state->active && !p.state->fb && !con.state->crtc && off == 2 &&
	    enc_off == 2);
	CK(d->mode_config.num_fb == 2);
	drm_framebuffer_put(&fb[0]);
	drm_framebuffer_put(&fb[1]);
	CK(dropped == 2);
	OK(console_test());
	drm_kms_helper_poll_fini(d);
	drm_dev_unregister(d);
	drm_atomic_helper_shutdown(d);
	CK(!d->fb_helper && !c.state->active && !p.state->fb && !con.state->crtc);
	for (int i = 0; i < 2; i++)
		drm_atomic_private_obj_fini(&priv[i]);
	drm_dp_aux_unregister(&aux);
	nvgpu_ttm_fini(&gpu);
	nvgpu_unload_fini(&gpu);
	dma_resv_fini(&vm_resv);
	drm_dev_put(d);
	kprintf("KMS PASS bad source, test-only, modeset, nonblocking flip, disable, "
	        "cleanup\n");
	return 0;
}
static int
probe_event(module_t mod, int type, void *arg)
{
	if (type == MOD_LOAD)
		test();
	return 0;
}
static moduledata_t kprobe = {"drm_kms_probe", probe_event, NULL};
DECLARE_MODULE(drm_kms_probe, kprobe, SI_SUB_DRIVERS, SI_ORDER_MIDDLE);
