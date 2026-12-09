KMOD = i915

# Follow the enabled inteldrm translation units in OpenBSD's files.drm.
I915_SRCS != awk '$$1 == "file" && $$2 ~ /^dev\/pci\/drm\/i915\// && \
    $$3 == "inteldrm" { sub(/^dev\/pci\/drm\/i915\//, "", $$2); print $$2 }' \
    ${.CURDIR}/../files.drm
.PATH: ${I915_SRCS:H:O:u:S,^,${.CURDIR}/,}
SRCS = ${I915_SRCS:T} i915_dfly.c i915_vm.c
SRCS += opt_ddb.h opt_drm.h opt_acpi.h bus_if.h device_if.h pci_if.h

KCFLAGS += -I${.CURDIR}
KCFLAGS += -I${SYSDIR}/dev/drm/native/include
KCFLAGS += -I${SYSDIR}/dev/drm/include
KCFLAGS += -I${SYSDIR}/dev/drm/include/drm
KCFLAGS += -I${SYSDIR}/dev/drm/include/uapi
KCFLAGS += -include ${.CURDIR}/i915_dfly.h
MKDEP += -include ${.CURDIR}/i915_dfly.h
KCFLAGS += -DKBUILD_MODNAME=\"${KMOD}\"

.include <bsd.kmod.mk>
