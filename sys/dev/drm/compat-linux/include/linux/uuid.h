/* OpenBSD and DragonFly use different kernel random-buffer names. */
#ifndef _DFLY_DRM_LINUX_UUID_H_
#define _DFLY_DRM_LINUX_UUID_H_

#include <sys/libkern.h>
#define arc4random_buf karc4random_buf
#include_next <linux/uuid.h>
#undef arc4random_buf

#endif
