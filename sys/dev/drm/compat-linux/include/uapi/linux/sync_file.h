/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

#ifndef _UAPI_LINUX_SYNC_FILE_H
#define _UAPI_LINUX_SYNC_FILE_H

#include <sys/ioccom.h>
#include <sys/types.h>

struct sync_fence_info {
	char obj_name[32];
	char driver_name[32];
	int32_t status;
	uint32_t flags;
	uint64_t timestamp_ns;
};

struct sync_file_info {
	char name[32];
	int32_t status;
	uint32_t flags;
	uint32_t num_fences;
	uint32_t pad;
	uint64_t sync_fence_info;
};

#define SYNC_IOC_MAGIC		'>'
#define SYNC_IOC_FILE_INFO	_IOWR(SYNC_IOC_MAGIC, 4, struct sync_file_info)

#endif
