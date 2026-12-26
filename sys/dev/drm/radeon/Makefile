# SPDX-License-Identifier: BSD-2-Clause
# Copyright (c) 2026 The DragonFly Project.  All rights reserved.

.include "../drm.mk"

KMOD = radeon

# Use the same core and ACPI sources as OpenBSD on amd64.
RADEON_SRCS != awk '$$1 == "file" && $$2 ~ /^dev\/pci\/drm\/radeon\// && \
    $$3 == "radeondrm" && (NF == 3 || (NF == 5 && $$4 == "&" && $$5 == "acpi")) \
    { sub(/^dev\/pci\/drm\/radeon\//, "", $$2); print $$2 }' \
    ${DRM_SRC_ROOT}/files.drm

.PATH: ${DRM_SRC_ROOT}/radeon
SRCS = ${RADEON_SRCS}
SRCS += radeon_vm_dfly.c
SRCS += opt_ddb.h opt_drm.h opt_acpi.h bus_if.h device_if.h pci_if.h isa_if.h

KCFLAGS += -I${.CURDIR}
KCFLAGS += ${DRM_INCLUDES}
KCFLAGS += -I${DRM_SRC_ROOT}/radeon -I${DRM_SRC_ROOT}/include/uapi/drm
KCFLAGS += -include ${.CURDIR}/radeon_dfly.h
MKDEP += -include ${.CURDIR}/radeon_dfly.h
KCFLAGS += -DKBUILD_MODNAME=\"${KMOD}\" -DDRM_TUNABLE_PREFIX=\"drm.radeon\"

# Limit upstream warning exceptions to the imported sources.
KCFLAGS += -Wno-redundant-decls
RADEON_WARN = -Wno-format -Wno-missing-prototypes \
    -Wno-unused-function -Wno-unused-variable -Wno-unused-const-variable \
    -Wno-unused-but-set-variable
KCFLAGS += ${.IMPSRC:M*/contrib/drm/*:C/.+/${RADEON_WARN}/}

.include <bsd.kmod.mk>
