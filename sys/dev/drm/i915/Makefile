KMOD = i915
I915_SRC_ROOT = ${.CURDIR}/../imported/i915

# Follow the enabled inteldrm translation units in OpenBSD's files.drm.
I915_SRCS != awk '$$1 == "file" && $$2 ~ /^dev\/pci\/drm\/i915\// && \
    $$3 == "inteldrm" { sub(/^dev\/pci\/drm\/i915\//, "", $$2); print $$2 }' \
    ${.CURDIR}/../imported/files.drm
I915_UPSTREAM_SRCS = ${I915_SRCS:Nintel_wakeref.c:Nintel_cpu_info.c:Ngt/agp_intel_gtt.c:Nsoc/intel_gmch.c:Ngt/shmem_utils.c:Ndisplay/intel_fbdev.c:Ndisplay/intel_fbdev_fb.c:Ngem/i915_gem_phys.c}

# Prefer native replacements over identically named files in subdirectories.
.PATH: ${.CURDIR}/../native/i915

SRCS = ${I915_UPSTREAM_SRCS:T}
SRCS += i915_wakeref.c i915_cpu_info.c agp_intel_gtt.c intel_gmch.c shmem_utils.c
SRCS += i915_fbdev.c i915_fbdev_fb.c i915_gem_dfly.c i915_dfly.c i915_vm.c
.if ${.MAKE.OS} == "DragonFly"
SRCS += i915_error.c
.endif
SRCS += i915_gem_phys.c
SRCS += opt_ddb.h opt_drm.h opt_acpi.h bus_if.h device_if.h pci_if.h isa_if.h

.PATH: ${I915_UPSTREAM_SRCS:H:O:u:S,^,${I915_SRC_ROOT}/,}

KCFLAGS += -I${I915_SRC_ROOT}
KCFLAGS += -I${.CURDIR}/../native/i915
.include "../drm.mk"
KCFLAGS += -include ${.CURDIR}/../native/i915/i915_dfly.h
MKDEP += -include ${.CURDIR}/../native/i915/i915_dfly.h
KCFLAGS += -DKBUILD_MODNAME=\"${KMOD}\"

# Only the PCH probes use OpenBSD's callback form of pci_find_device().
PCH_intel_pch.o = -include drm/i915_obs_pch.h
PCH_intel_cx0_phy.o = -include drm/i915_obs_pch.h
KCFLAGS += ${PCH_${.TARGET:T}}

# Upstream grows arrays with memcpy(new, NULL, 0) on first allocation.
EMPTY_COPY_intel_global_state.o = -DDRM_ALLOW_EMPTY_COPY
KCFLAGS += ${EMPTY_COPY_${.TARGET:T}}

# i915_attach calls i915_init once under i915_token.
DRM_INIT_i915_module.o = -DDRM_INIT_ON_ATTACH=\"i915_init\"
KCFLAGS += ${DRM_INIT_${.TARGET:T}}

# Imported OpenBSD/Linux DRM sources; suppress upstream warning noise instead
# of patching dozens of files individually.
KCFLAGS += -Wno-redundant-decls -Wno-format
KCFLAGS += -Wno-unused-function -Wno-unused-variable -Wno-unused-const-variable
KCFLAGS += -Wno-unused-but-set-variable -Wno-maybe-uninitialized -Wno-missing-prototypes

.include <bsd.kmod.mk>

intel_pch.o intel_cx0_phy.o: ${DRM_ROOT}/compat-openbsd/include/drm/i915_obs_pch.h
