/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

/* DRM's view of a firmware image owned by the DragonFly firmware service. */
#ifndef _DRM_SYS_FIRMWARE_H_
#define _DRM_SYS_FIRMWARE_H_

#define firmware dfly_firmware
#include_next <sys/firmware.h>
#undef firmware

/*
 * Keep the native object and its reference count. Imported drivers call the
 * length size, while native DRM consumers call it datasize. The alias type
 * permits reading the object returned by firmware_get through either view.
 */
struct firmware {
	const char *name;
	const uint8_t *data;
	union {
		size_t datasize;
		size_t size;
	};
	unsigned int version;
} __attribute__((__may_alias__));

_Static_assert(sizeof(struct firmware) == sizeof(struct dfly_firmware),
    "firmware size");
_Static_assert(_Alignof(struct firmware) == _Alignof(struct dfly_firmware),
    "firmware alignment");
#define DRM_FW_CHECK_FIELD(f)						\
	_Static_assert(__builtin_offsetof(struct firmware, f) ==		\
	    __builtin_offsetof(struct dfly_firmware, f) &&		\
	    __builtin_types_compatible_p(__typeof__(((struct firmware *)0)->f), \
	    __typeof__(((struct dfly_firmware *)0)->f)), "firmware " #f)
DRM_FW_CHECK_FIELD(name);
DRM_FW_CHECK_FIELD(data);
DRM_FW_CHECK_FIELD(datasize);
DRM_FW_CHECK_FIELD(version);
#undef DRM_FW_CHECK_FIELD

static inline const struct firmware *
drm_firmware_get(const char *name)
{
	return (const struct firmware *)firmware_get(name);
}

static inline void
drm_firmware_put(const struct firmware *fw, int flags)
{
	firmware_put((const struct dfly_firmware *)fw, flags);
}

static inline const struct firmware *
drm_firmware_register(const char *name, const void *data, size_t size,
    unsigned int version, const struct firmware *parent)
{
	return (const struct firmware *)firmware_register(name, data, size,
	    version, (const struct dfly_firmware *)parent);
}

#define firmware_get		drm_firmware_get
#define firmware_put		drm_firmware_put
#define firmware_register	drm_firmware_register

#endif
