/* Public domain. */
#ifndef _DRM_LINUX_PFN_H_
#define _DRM_LINUX_PFN_H_

#include <sys/param.h>

#define PFN_UP(x)	(((x) + PAGE_SIZE - 1) >> PAGE_SHIFT)

#endif
