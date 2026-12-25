# Shared header search order for DRM and its drivers. Local headers may
# use include_next to extend their imported counterparts.
DRM_ROOT = ${.CURDIR}/..
KCFLAGS += -I${DRM_ROOT}/native/include
KCFLAGS += -I${DRM_ROOT}/compat-openbsd/include
KCFLAGS += -I${DRM_ROOT}/compat-linux/include
KCFLAGS += -I${DRM_ROOT}/imported/include
KCFLAGS += -I${DRM_ROOT}/imported/include/drm
KCFLAGS += -I${DRM_ROOT}/imported/include/uapi

# Keep uninitialized-value diagnostics enabled for native and compat code.
KCFLAGS += ${.IMPSRC:M*/imported/*:C/.+/-Wno-maybe-uninitialized/}
