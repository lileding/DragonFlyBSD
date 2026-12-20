/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 *
 * Interrupt ingress boundary for the native NVIDIA GPU driver.
 */

#ifndef _NVGPU_INTR_H_
#define _NVGPU_INTR_H_

#include <stdbool.h>
#include <sys/queue.h>
#include <sys/stdint.h>

struct nvgpu_device;
struct nvgsp_channel_submission;
struct nvgpu_future;

/* Driver-private semaphore identity shared by channel and interrupt code. */
struct nvgpu_sema {
	TAILQ_ENTRY(nvgpu_sema) link;
	struct nvgpu_device *device;
	struct nvgpu_future *future;
	volatile uint32_t *address;
	uint32_t target;
	uint32_t chid;
	int error;
};

/*
 * Start interrupt delivery and its process-context event worker for device.
 * Device owns the resulting state until nvgpu_intr_stop() returns.
 */
int nvgpu_intr_start(struct nvgpu_device *device);

/*
 * Synchronously disable interrupt delivery and release device interrupt state.
 * New channel submissions must already be blocked and no future may be parked.
 */
void nvgpu_intr_stop(struct nvgpu_device *device);

/*
 * Park the future and ring the doorbell under the same spin lock.
 *
 * This function is MPSAFE.  On zero interrupt state owns future until GPU
 * completion transfers it to the scheduler.  On error caller keeps ownership.
 */
int nvgpu_intr_park(struct nvgpu_sema *sema, struct nvgpu_future *future,
	struct nvgsp_channel_submission *submission);

/* Driver-private interrupt fanout controls. */
void nvgpu_intr_enable_display_dispatch(struct nvgpu_device *device);
void nvgpu_intr_disable_display_dispatch(struct nvgpu_device *device);
void nvgpu_intr_report_channel_fault(struct nvgpu_device *device,
	uint32_t channel_id);

#endif /* _NVGPU_INTR_H_ */
