.PATH: ${.CURDIR}/../native ${.CURDIR}/.. ${.CURDIR}/../clients ${.CURDIR}/../display \
       ${.CURDIR}/../ttm ${.CURDIR}/../scheduler

KMOD = drm

# OpenBSD files.drm plus the PCI attachment from dev/pci/files.pci.
# DragonFly supplies the native services implemented in drm_linux.c.
SRCS = \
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
	drm_drv.c \
	drm_dumb_buffers.c \
	drm_edid.c \
	drm_eld.c \
	drm_encoder.c \
	drm_exec.c \
	drm_fb_dma_helper.c \
	drm_fb_helper.c \
	drm_fbdev_dma.c \
	drm_fbdev_ttm.c \
	drm_file.c \
	drm_flip_work.c \
	drm_format_helper.c \
	drm_fourcc.c \
	drm_framebuffer.c \
	drm_gem.c \
	drm_gem_atomic_helper.c \
	drm_gem_dma_helper.c \
	drm_gem_framebuffer_helper.c \
	drm_ioctl.c \
	drm_kms_helper_common.c \
	drm_managed.c \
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
	drm_pci.c \
	drm_plane.c \
	drm_plane_helper.c \
	drm_prime.c \
	drm_print.c \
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
	drm_client_setup.c \
	drm_fbdev_client.c \
	drm_dp_dual_mode_helper.c \
	drm_dp_helper.c \
	drm_dp_mst_topology.c \
	drm_dsc_helper.c \
	drm_hdcp_helper.c \
	drm_hdmi_helper.c \
	drm_scdc_helper.c \
	drm_gem_ttm_helper.c \
	ttm_backup.c \
	ttm_bo.c \
	ttm_bo_util.c \
	ttm_bo_vm.c \
	ttm_device.c \
	ttm_execbuf_util.c \
	ttm_module.c \
	ttm_pool.c \
	ttm_range_manager.c \
	ttm_resource.c \
	ttm_sys_manager.c \
	ttm_tt.c \
	sched_entity.c \
	sched_fence.c \
	sched_main.c

SRCS += \
	drm_phys.c \
	drm_platform.c \
	linux_async.c \
	linux_compat.c \
	linux_completion.c \
	linux_dma-buf.c \
	linux_dma.c \
	linux_dmi.c \
	linux_fence-array.c \
	linux_fence-chain.c \
	linux_fence.c \
	linux_hrtimer.c \
	linux_i2c.c \
	linux_interval_tree.c \
	linux_iomapping.c \
	linux_irq.c \
	linux_kobject.c \
	linux_kthread.c \
	linux_pci.c \
	linux_pm_qos.c \
	linux_printf.c \
	linux_radix.c \
	linux_rcu.c \
	linux_scatterlist.c \
	linux_sched.c \
	linux_shmem.c \
	linux_sync_file.c \
	linux_tasklet.c \
	linux_vmalloc.c \
	linux_wait.c \
	linux_workqueue.c \
	linux_xarray.c \
	linux_wwmutex.c

SRCS += opt_ddb.h opt_drm.h bus_if.h device_if.h pci_if.h

KCFLAGS += -I${SYSDIR}/dev/drm/native/include
KCFLAGS += -I${SYSDIR}/dev/drm/include
KCFLAGS += -I${SYSDIR}/dev/drm/include/drm
KCFLAGS += -I${SYSDIR}/dev/drm/include/uapi
KCFLAGS += -include ${SYSDIR}/dev/drm/kconfig.h
# bsd.dep.mk filters -include out of CFLAGS when invoking mkdep.
MKDEP += -include ${SYSDIR}/dev/drm/kconfig.h
KCFLAGS += -DKBUILD_MODNAME=\"${KMOD}\"

.include <bsd.kmod.mk>
