# SPDX-License-Identifier: BSD-2-Clause
# Copyright (c) 2026 The DragonFly Project.  All rights reserved.

# Shared header search order for DRM and its drivers. Local headers may
# use include_next to extend their imported counterparts.
DRM_ROOT = ${.CURDIR}/..
DRM_SRC_ROOT = ${.CURDIR:H:H:H}/contrib/drm

DRM_INCLUDES += -I${DRM_ROOT}/include
DRM_INCLUDES += -I${DRM_ROOT}/compat-openbsd/include
DRM_INCLUDES += -I${DRM_ROOT}/compat-linux/include
DRM_INCLUDES += -I${DRM_SRC_ROOT}/include
DRM_INCLUDES += -I${DRM_SRC_ROOT}/include/drm
DRM_INCLUDES += -I${DRM_SRC_ROOT}/include/uapi

# Keep uninitialized-value diagnostics enabled for native and compat code.
KCFLAGS += ${.IMPSRC:M*/contrib/drm/*:C/.+/-Wno-maybe-uninitialized/}
