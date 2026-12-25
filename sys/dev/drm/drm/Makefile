KMOD = drm

DRM_SRC_ROOT = ${.CURDIR}/../imported

# Search native first for complete DragonFly replacements.
.PATH: ${.CURDIR}/../native/drm ${.CURDIR}/../native/ttm
.PATH: ${.CURDIR}/../native/scheduler ${.CURDIR}/../compat-linux

SRCS = ${DRM_UPSTREAM_SRCS:T} \
	drm_drv.c \
	drm_fbdev_dma.c \
	drm_fbdev_ttm.c \
	drm_file.c \
	drm_gem.c \
	drm_gem_dma_helper.c \
	drm_gem_framebuffer_helper.c \
	drm_gem_ttm_helper.c \
	drm_ioctl.c \
	drm_managed.c \
	drm_pci.c \
	drm_phys.c \
	drm_platform.c \
	drm_prime_dfly.c \
	drm_print.c \
	drm_syncobj_dfly.c \
	drm_vblank_timer.c \
	linux_acpi.c \
	linux_backlight.c \
	linux_compat.c \
	linux_completion.c \
	linux_dma-buf.c \
	linux_dma.c \
	linux_dmi.c \
	linux_fence-array.c \
	linux_fence-chain.c \
	linux_fence.c \
	linux_timer.c \
	linux_hrtimer.c \
	linux_i2c.c \
	linux_iomapping.c \
	linux_irq.c \
	linux_kobject.c \
	linux_kthread.c \
	linux_pci.c \
	linux_pm_qos.c \
	linux_printf.c \
	linux_ratelimit.c \
	linux_rcu.c \
	linux_scatterlist.c \
	linux_sched.c \
	linux_shmem.c \
	linux_shrinker.c \
	linux_sync_file.c \
	linux_tasklet.c \
	linux_vmalloc.c \
	linux_wait.c \
	linux_workqueue.c \
	linux_xarray.c \
	linux_wwmutex.c \
	sched_entity.c \
	sched_fence.c \
	ttm_backup.c \
	ttm_bo_vm.c \
	ttm_pool.c \
	ttm_tt.c

DRM_UPSTREAM_SRCS = \
	buddy.c \
	dma-resv.c \
	drm_atomic.c \
	drm_atomic_helper.c \
	drm_atomic_state_helper.c \
	drm_atomic_uapi.c \
	drm_auth.c \
	drm_blend.c \
	drm_bridge.c \
	drm_buddy.c \
	drm_cache.c \
	drm_client.c \
	drm_client_event.c \
	drm_client_modeset.c \
	drm_color_mgmt.c \
	drm_connector.c \
	drm_crtc.c \
	drm_crtc_helper.c \
	drm_damage_helper.c \
	drm_displayid.c \
	drm_dumb_buffers.c \
	drm_edid.c \
	drm_eld.c \
	drm_encoder.c \
	drm_exec.c \
	drm_fb_dma_helper.c \
	drm_fb_helper.c \
	drm_flip_work.c \
	drm_format_helper.c \
	drm_fourcc.c \
	drm_framebuffer.c \
	drm_gem_atomic_helper.c \
	drm_kms_helper_common.c \
	drm_mipi_dsi.c \
	drm_mm.c \
	drm_mode_config.c \
	drm_mode_object.c \
	drm_modes.c \
	drm_modeset_helper.c \
	drm_modeset_lock.c \
	drm_mtrr.c \
	drm_panel.c \
	drm_panel_backlight_quirks.c \
	drm_panel_orientation_quirks.c \
	drm_plane.c \
	drm_plane_helper.c \
	drm_prime.c \
	drm_probe_helper.c \
	drm_property.c \
	drm_rect.c \
	drm_self_refresh_helper.c \
	drm_suballoc.c \
	drm_syncobj.c \
	drm_trace_points.c \
	drm_vblank.c \
	drm_vblank_work.c \
	drm_vma_manager.c \
	hdmi.c \
	linux_list_sort.c \
	linux_sort.c \
	linux_sort_r.c \
	clients/drm_client_setup.c \
	clients/drm_fbdev_client.c \
	display/drm_dp_dual_mode_helper.c \
	display/drm_dp_helper.c \
	display/drm_dp_mst_topology.c \
	display/drm_dsc_helper.c \
	display/drm_hdcp_helper.c \
	display/drm_hdmi_helper.c \
	display/drm_scdc_helper.c \
	ttm/ttm_bo.c \
	ttm/ttm_bo_util.c \
	ttm/ttm_device.c \
	ttm/ttm_execbuf_util.c \
	ttm/ttm_module.c \
	ttm/ttm_range_manager.c \
	ttm/ttm_resource.c \
	ttm/ttm_sys_manager.c \
	scheduler/sched_main.c \
	linux_radix.c

SRCS += opt_ddb.h opt_drm.h bus_if.h device_if.h pci_if.h

.PATH: ${DRM_UPSTREAM_SRCS:H:O:u:S,^,${DRM_SRC_ROOT}/,}

KCFLAGS += -I${DRM_SRC_ROOT}
KCFLAGS += -I${DRM_SRC_ROOT}/clients
KCFLAGS += -I${DRM_SRC_ROOT}/display
KCFLAGS += -I${DRM_SRC_ROOT}/ttm
KCFLAGS += -I${DRM_SRC_ROOT}/scheduler
.include "../drm.mk"
KCFLAGS += -include ${DRM_ROOT}/kconfig.h
# bsd.dep.mk filters -include out of CFLAGS when invoking mkdep.
MKDEP += -include ${DRM_ROOT}/kconfig.h
KCFLAGS += -DKBUILD_MODNAME=\"${KMOD}\"

# Upstream array growth starts with memcpy(new, NULL, 0). Keep allocation
# failure recoverable where the former native paths used M_NULLOK.
ALLOC_buddy.o = -DDRM_GFP_KERNEL_MAYFAIL
ALLOC_drm_atomic.o = -DDRM_ALLOW_EMPTY_COPY
ALLOC_drm_atomic_uapi.o = -DDRM_ALLOW_EMPTY_COPY -DDRM_GFP_KERNEL_MAYFAIL
ALLOC_drm_client_modeset.o = -DDRM_ALLOW_EMPTY_COPY -DDRM_GFP_KERNEL_MAYFAIL
ALLOC_linux_radix.o = -include drm/drm_obs_malloc.h
KCFLAGS += ${ALLOC_${.TARGET:T}}

# Imported OpenBSD/Linux DRM sources; suppress upstream warning noise instead
# of patching dozens of files individually.
KCFLAGS += -Wno-redundant-decls -Wno-format
KCFLAGS += -Wno-unused-function -Wno-unused-variable -Wno-unused-const-variable
KCFLAGS += -Wno-unused-but-set-variable -Wno-maybe-uninitialized -Wno-missing-prototypes
OBS_CURPROC_drm_framebuffer.o += -include ${DRM_ROOT}/compat-openbsd/include/drm/drm_obs_curproc.h
KCFLAGS += ${OBS_CURPROC_${.TARGET:T}}

# Keep the existing drm.client.active tunable under its own namespace.
DRM_PARAMS_drm_client_setup.o = -include linux/moduleparam.h -DDRM_TUNABLE_PREFIX=\"drm.client\"
KCFLAGS += ${DRM_PARAMS_${.TARGET:T}}

# Only these TTM and scheduler units use recursive IPL_NONE spinlocks.
RECURSIVE_SPIN_ttm_device.o = ttm
RECURSIVE_SPIN_ttm_range_manager.o = ttm
RECURSIVE_SPIN_ttm_resource.o = ttm
RECURSIVE_SPIN_sched_entity.o = drmsched
RECURSIVE_SPIN_sched_main.o = drmsched
KCFLAGS += ${RECURSIVE_SPIN_${.TARGET:T}:S/^/-DDRM_RECURSIVE_SPIN=/}

.include <bsd.kmod.mk>

# Forced includes are invisible to mkdep.
linux_radix.o: ${DRM_ROOT}/compat-openbsd/include/drm/drm_obs_malloc.h
drm_client_setup.o: ${DRM_ROOT}/compat-linux/include/linux/moduleparam.h
drm_framebuffer.o: ${DRM_ROOT}/compat-openbsd/include/drm/drm_obs_curproc.h
