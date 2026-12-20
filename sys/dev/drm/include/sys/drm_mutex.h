/* Public domain. */
#ifndef _DRM_DFLY_MUTEX_H_
#define _DRM_DFLY_MUTEX_H_

#include <sys/lock.h>

/* Keep the imported tag without renaming struct members called mutex. */
struct mutex {
	struct lock native;
};

static inline struct lock *
drm_mutex_native(struct mutex *mtx)
{
	return &mtx->native;
}

static inline struct lock *
drm_lock_native(struct lock *lock)
{
	return lock;
}

#define drm_lock_ptr(l)	_Generic((l), struct mutex *: drm_mutex_native,	\
			    struct lock *: drm_lock_native)(l)

#endif
