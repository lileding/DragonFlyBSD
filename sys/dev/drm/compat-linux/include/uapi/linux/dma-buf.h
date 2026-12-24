/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

#ifndef _UAPI_LINUX_DMA_BUF_H
#define _UAPI_LINUX_DMA_BUF_H

#include <sys/ioccom.h>
#include <sys/types.h>

struct dma_buf_sync {
	uint64_t flags;
};

#define DMA_BUF_SYNC_READ	(1ULL << 0)
#define DMA_BUF_SYNC_WRITE	(1ULL << 1)
#define DMA_BUF_SYNC_RW		(DMA_BUF_SYNC_READ | DMA_BUF_SYNC_WRITE)
#define DMA_BUF_SYNC_START	0ULL
#define DMA_BUF_SYNC_END	(1ULL << 2)
#define DMA_BUF_SYNC_VALID_FLAGS_MASK	(DMA_BUF_SYNC_RW | DMA_BUF_SYNC_END)
#define DMA_BUF_IOCTL_SYNC	_IOW('b', 0, struct dma_buf_sync)

#endif
