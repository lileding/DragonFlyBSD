/* Public domain. */
#ifndef _DFLY_DRM_FILE_H_
#define _DFLY_DRM_FILE_H_

#include_next <drm/drm_file.h>

extern struct dev_ops drm_cdevsw;
int drm_errno_native(int);

#endif
