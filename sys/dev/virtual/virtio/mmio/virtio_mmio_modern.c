/*-
 * Copyright (c) 2014 Ruslan Bukin <br@bsdpad.com>
 * Copyright (c) 2014 The FreeBSD Foundation
 * All rights reserved.
 *
 * This software was developed by SRI International and the University of
 * Cambridge Computer Laboratory under DARPA/AFRL contract (FA8750-10-C-0237)
 * ("CTSRD"), as part of the DARPA CRASH research programme.
 *
 * Portions of this software were developed by Andrew Turner
 * under sponsorship from the FreeBSD Foundation.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*
 * VirtIO MMIO version 2 (VirtIO 1.0 modern) transport driver.
 * Legacy VirtIO MMIO v1 devices remain handled by virtio_mmio.c.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/endian.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/rman.h>

#include <machine/atomic.h>
#include <machine/cpu.h>

#include <dev/virtual/virtio/virtio/virtio_v1.h>
#include <dev/virtual/virtio/virtio/virtqueue_v1.h>
#include <dev/virtual/virtio/mmio/virtio_mmio.h>

#include "virtio_v1_bus_if.h"
#include "virtio_v1_if.h"

#define VTMMIO_V1_MAX_VQ_SIZE	32768

struct vtmmio_v1_virtqueue {
	struct virtqueue	*vtv_vq;
	int			 vtv_no_intr;
};

struct vtmmio_v1_softc {
	device_t			 dev;
	struct resource			*mem_res;
	int				 mem_rid;
	struct resource			*irq_res;
	int				 irq_rid;
	void				*ih;
	volatile int			 intr_stopped;
	volatile int			 intr_inprog;

	uint64_t			 vtmmio_features;
	device_t			 vtmmio_child_dev;
	struct virtio_feature_desc	*vtmmio_child_feat_desc;

	int				 vtmmio_nvqs;
	struct vtmmio_v1_virtqueue	*vtmmio_vqs;
};

static inline uint32_t
vtmmio_v1_read_4(struct vtmmio_v1_softc *sc, bus_size_t off)
{
	return (bus_read_4(sc->mem_res, off));
}

static inline void
vtmmio_v1_write_4(struct vtmmio_v1_softc *sc, bus_size_t off, uint32_t val)
{
	bus_write_4(sc->mem_res, off, val);
}

static inline void
vtmmio_v1_write_paddr(struct vtmmio_v1_softc *sc, bus_size_t lo, bus_size_t hi,
    vm_paddr_t paddr)
{
	vtmmio_v1_write_4(sc, lo, (uint32_t)paddr);
	vtmmio_v1_write_4(sc, hi, (uint32_t)((uint64_t)paddr >> 32));
}

static uint8_t
vtmmio_v1_get_status(struct vtmmio_v1_softc *sc)
{
	return ((uint8_t)vtmmio_v1_read_4(sc, VIRTIO_MMIO_STATUS));
}

static void
vtmmio_v1_set_status(struct vtmmio_v1_softc *sc, uint8_t status)
{
	if (status != VIRTIO_CONFIG_STATUS_RESET)
		status |= vtmmio_v1_get_status(sc);
	vtmmio_v1_write_4(sc, VIRTIO_MMIO_STATUS, status);
}

static void
vtmmio_v1_reset(struct vtmmio_v1_softc *sc)
{
	int i;
	uint8_t status;

	vtmmio_v1_set_status(sc, VIRTIO_CONFIG_STATUS_RESET);
	for (i = 0; i < 100000; i++) {
		status = vtmmio_v1_get_status(sc);
		if (status == VIRTIO_CONFIG_STATUS_RESET)
			return;
		if (status == 0xFF) {
			device_printf(sc->dev, "device absent during reset\n");
			return;
		}
		if (i < 1000)
			cpu_pause();
		else
			DELAY(10);
	}
	device_printf(sc->dev, "reset timed out (status %#x)\n",
	    vtmmio_v1_get_status(sc));
}

static void
vtmmio_v1_select_virtqueue(struct vtmmio_v1_softc *sc, int idx)
{
	vtmmio_v1_write_4(sc, VIRTIO_MMIO_QUEUE_SEL, idx);
}

static void
vtmmio_v1_set_virtqueue(struct vtmmio_v1_softc *sc, struct virtqueue *vq)
{
	vtmmio_v1_write_4(sc, VIRTIO_MMIO_QUEUE_NUM,
	    virtio_v1_virtqueue_size(vq));
	vtmmio_v1_write_paddr(sc, VIRTIO_MMIO_QUEUE_DESC_LOW,
	    VIRTIO_MMIO_QUEUE_DESC_HIGH, virtio_v1_virtqueue_desc_paddr(vq));
	vtmmio_v1_write_paddr(sc, VIRTIO_MMIO_QUEUE_AVAIL_LOW,
	    VIRTIO_MMIO_QUEUE_AVAIL_HIGH, virtio_v1_virtqueue_avail_paddr(vq));
	vtmmio_v1_write_paddr(sc, VIRTIO_MMIO_QUEUE_USED_LOW,
	    VIRTIO_MMIO_QUEUE_USED_HIGH, virtio_v1_virtqueue_used_paddr(vq));
}

static void
vtmmio_v1_enable_virtqueues(struct vtmmio_v1_softc *sc)
{
	int idx;

	for (idx = 0; idx < sc->vtmmio_nvqs; idx++) {
		vtmmio_v1_select_virtqueue(sc, idx);
		if (vtmmio_v1_read_4(sc, VIRTIO_MMIO_QUEUE_READY) != 0)
			continue;
		vtmmio_v1_write_4(sc, VIRTIO_MMIO_QUEUE_READY, 1);
	}
}

static uint16_t
vtmmio_v1_read_vq_size(struct vtmmio_v1_softc *sc)
{
	uint32_t max_size;

	max_size = vtmmio_v1_read_4(sc, VIRTIO_MMIO_QUEUE_NUM_MAX);
	if (max_size > VTMMIO_V1_MAX_VQ_SIZE)
		max_size = VTMMIO_V1_MAX_VQ_SIZE;
	return ((uint16_t)max_size);
}

static void
vtmmio_v1_free_interrupts(struct vtmmio_v1_softc *sc)
{
	if (sc->ih != NULL) {
		atomic_swap_int(&sc->intr_stopped, 1);
		bus_teardown_intr(sc->dev, sc->irq_res, sc->ih);
		sc->ih = NULL;
		while (atomic_load_acq_int(&sc->intr_inprog) != 0) {
			tsleep_interlock(sc, 0);
			if (atomic_load_acq_int(&sc->intr_inprog) != 0)
				tsleep(sc, PINTERLOCKED, "vtmmioirq", hz / 10);
		}
	}

	if (sc->irq_res != NULL) {
		bus_release_resource(sc->dev, SYS_RES_IRQ, sc->irq_rid,
		    sc->irq_res);
		sc->irq_res = NULL;
		sc->irq_rid = 0;
	}
}

static void
vtmmio_v1_free_virtqueues(struct vtmmio_v1_softc *sc)
{
	struct vtmmio_v1_virtqueue *vqx;
	int idx;

	if (sc->vtmmio_vqs == NULL) {
		sc->vtmmio_nvqs = 0;
		return;
	}

	for (idx = 0; idx < sc->vtmmio_nvqs; idx++) {
		vqx = &sc->vtmmio_vqs[idx];

		vtmmio_v1_select_virtqueue(sc, idx);
		vtmmio_v1_write_4(sc, VIRTIO_MMIO_QUEUE_READY, 0);
		(void)vtmmio_v1_read_4(sc, VIRTIO_MMIO_QUEUE_READY);

		virtio_v1_virtqueue_free(vqx->vtv_vq);
		vqx->vtv_vq = NULL;
	}

	kfree(sc->vtmmio_vqs, M_DEVBUF);
	sc->vtmmio_vqs = NULL;
	sc->vtmmio_nvqs = 0;
}

static void
vtmmio_v1_release_child_resources(struct vtmmio_v1_softc *sc)
{
	vtmmio_v1_free_interrupts(sc);
	vtmmio_v1_free_virtqueues(sc);
}

static void
vtmmio_v1_vq_intr(void *arg)
{
	struct vtmmio_v1_softc *sc = arg;
	struct vtmmio_v1_virtqueue *vqx;
	device_t child;
	uint32_t status;
	int idx;

	atomic_fetchadd_int(&sc->intr_inprog, 1);
	if (atomic_load_acq_int(&sc->intr_stopped) != 0)
		goto out;

	status = vtmmio_v1_read_4(sc, VIRTIO_MMIO_INTERRUPT_STATUS) &
	    (VIRTIO_MMIO_INT_VRING | VIRTIO_MMIO_INT_CONFIG);
	if (status == 0)
		goto out;
	vtmmio_v1_write_4(sc, VIRTIO_MMIO_INTERRUPT_ACK, status);

	if ((status & VIRTIO_MMIO_INT_CONFIG) != 0) {
		child = sc->vtmmio_child_dev;
		if (child != NULL && device_is_attached(child))
			VIRTIO_V1_CONFIG_CHANGE(child);
	}

	if ((status & VIRTIO_MMIO_INT_VRING) != 0) {
		for (idx = 0; idx < sc->vtmmio_nvqs; idx++) {
			vqx = &sc->vtmmio_vqs[idx];
			if (vqx->vtv_no_intr == 0)
				virtio_v1_virtqueue_intr(vqx->vtv_vq);
		}
	}

out:
	if (atomic_fetchadd_int(&sc->intr_inprog, -1) == 1 &&
	    atomic_load_acq_int(&sc->intr_stopped) != 0)
		wakeup(sc);
}

static void
vtmmio_v1_child_detached(device_t dev, device_t child __unused)
{
	struct vtmmio_v1_softc *sc = device_get_softc(dev);

	vtmmio_v1_reset(sc);
	vtmmio_v1_release_child_resources(sc);
	sc->vtmmio_child_feat_desc = NULL;
	sc->vtmmio_features = 0;

	/* After the reset, retell the host we've noticed this device. */
	vtmmio_v1_set_status(sc, VIRTIO_CONFIG_STATUS_ACK);
}

static void
vtmmio_v1_probe_and_attach_child(struct vtmmio_v1_softc *sc)
{
	device_t dev, child;
	int error;

	dev = sc->dev;
	child = sc->vtmmio_child_dev;
	if (child == NULL || device_get_state(child) != DS_NOTPRESENT)
		return;

	vtmmio_v1_set_status(sc, VIRTIO_CONFIG_STATUS_DRIVER);
	error = device_probe_and_attach(child);
	if (error != 0 || device_get_state(child) == DS_NOTPRESENT) {
		vtmmio_v1_set_status(sc, VIRTIO_CONFIG_STATUS_FAILED);
		vtmmio_v1_child_detached(dev, child);
	} else {
		/* Polling drivers do not call setup_intr(). */
		vtmmio_v1_enable_virtqueues(sc);
		vtmmio_v1_set_status(sc, VIRTIO_CONFIG_STATUS_DRIVER_OK);
		error = VIRTIO_V1_ATTACH_COMPLETED(child);
		if (error != 0) {
			device_printf(child, "attach completion failed: %d\n",
			    error);
			vtmmio_v1_set_status(sc, VIRTIO_CONFIG_STATUS_FAILED);
			error = device_detach(child);
			if (error != 0)
				device_printf(child, "detach failed: %d\n",
				    error);
		}
	}
}

static int
vtmmio_v1_probe(device_t dev)
{
	struct resource *res;
	uint32_t magic, version, devid;
	int rid, error;

	rid = 0;
	res = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid, RF_ACTIVE);
	if (res == NULL) {
		if (bootverbose)
			device_printf(dev, "Cannot allocate memory window.\n");
		return (ENXIO);
	}

	error = ENXIO;
	if (rman_get_size(res) < VIRTIO_MMIO_CONFIG)
		goto out;
	magic = bus_read_4(res, VIRTIO_MMIO_MAGIC_VALUE);
	version = bus_read_4(res, VIRTIO_MMIO_VERSION);
	devid = bus_read_4(res, VIRTIO_MMIO_DEVICE_ID);
	if (magic == VIRTIO_MMIO_MAGIC_VIRT && version == 2 && devid != 0) {
		device_set_desc(dev, "VirtIO MMIO (modern) adapter");
		error = BUS_PROBE_DEFAULT;
	}

out:
	bus_release_resource(dev, SYS_RES_MEMORY, rid, res);
	return (error);
}

static int
vtmmio_v1_detach(device_t dev)
{
	struct vtmmio_v1_softc *sc = device_get_softc(dev);
	device_t child;
	int error;

	if ((child = sc->vtmmio_child_dev) != NULL) {
		error = device_delete_child(dev, child);
		if (error != 0)
			return (error);
		sc->vtmmio_child_dev = NULL;
	}

	if (sc->mem_res != NULL) {
		vtmmio_v1_reset(sc);
		vtmmio_v1_release_child_resources(sc);
		bus_release_resource(dev, SYS_RES_MEMORY, sc->mem_rid,
		    sc->mem_res);
		sc->mem_res = NULL;
	}

	return (0);
}

static int
vtmmio_v1_attach(device_t dev)
{
	struct vtmmio_v1_softc *sc = device_get_softc(dev);
	device_t child;
	int rid;

	sc->dev = dev;
	rid = 0;
	sc->mem_res = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid,
	    RF_ACTIVE);
	if (sc->mem_res == NULL) {
		device_printf(dev, "Cannot allocate memory window.\n");
		return (ENXIO);
	}
	sc->mem_rid = rid;
	if (rman_get_size(sc->mem_res) < VIRTIO_MMIO_CONFIG) {
		device_printf(dev, "MMIO window too small (%#lx)\n",
		    rman_get_size(sc->mem_res));
		vtmmio_v1_detach(dev);
		return (ENXIO);
	}

	vtmmio_v1_reset(sc);
	vtmmio_v1_set_status(sc, VIRTIO_CONFIG_STATUS_ACK);

	child = device_add_child(dev, NULL, -1);
	if (child == NULL) {
		device_printf(dev, "Cannot create child device.\n");
		vtmmio_v1_set_status(sc, VIRTIO_CONFIG_STATUS_FAILED);
		vtmmio_v1_detach(dev);
		return (ENOMEM);
	}

	sc->vtmmio_child_dev = child;
	vtmmio_v1_probe_and_attach_child(sc);
	return (0);
}

static int
vtmmio_v1_shutdown(device_t dev)
{
	(void)bus_generic_shutdown(dev);
	vtmmio_v1_reset(device_get_softc(dev));
	return (0);
}

static void
vtmmio_v1_driver_added(device_t dev, driver_t *driver __unused)
{
	vtmmio_v1_probe_and_attach_child(device_get_softc(dev));
}

static int
vtmmio_v1_read_ivar(device_t dev, device_t child, int index, uintptr_t *result)
{
	struct vtmmio_v1_softc *sc = device_get_softc(dev);

	if (sc->vtmmio_child_dev != child)
		return (ENOENT);

	switch (index) {
	case VIRTIO_IVAR_DEVTYPE:
	case VIRTIO_IVAR_SUBDEVICE:
		*result = vtmmio_v1_read_4(sc, VIRTIO_MMIO_DEVICE_ID);
		break;
	case VIRTIO_IVAR_VENDOR:
		*result = vtmmio_v1_read_4(sc, VIRTIO_MMIO_VENDOR_ID);
		break;
	case VIRTIO_IVAR_SUBVENDOR:
	case VIRTIO_IVAR_DEVICE:
		*result = 0;
		break;
	case VIRTIO_IVAR_MODERN:
		*result = 1;
		break;
	default:
		return (ENOENT);
	}

	return (0);
}

static int
vtmmio_v1_write_ivar(device_t dev, device_t child, int index, uintptr_t value)
{
	struct vtmmio_v1_softc *sc = device_get_softc(dev);

	if (sc->vtmmio_child_dev != child)
		return (ENOENT);

	switch (index) {
	case VIRTIO_IVAR_FEATURE_DESC:
		sc->vtmmio_child_feat_desc = (void *)value;
		return (0);
	default:
		return (ENOENT);
	}
}

static void
vtmmio_v1_describe_features(struct vtmmio_v1_softc *sc, const char *msg,
    uint64_t features)
{
	if (device_is_attached(sc->vtmmio_child_dev) || bootverbose == 0)
		return;
	virtio_v1_describe(sc->dev, msg, features, sc->vtmmio_child_feat_desc);
}

static uint64_t
vtmmio_v1_negotiate_features(device_t dev, uint64_t child_features)
{
	struct vtmmio_v1_softc *sc = device_get_softc(dev);
	uint64_t host_features, features;

	vtmmio_v1_write_4(sc, VIRTIO_MMIO_HOST_FEATURES_SEL, 1);
	host_features = (uint64_t)vtmmio_v1_read_4(sc, VIRTIO_MMIO_HOST_FEATURES) << 32;
	vtmmio_v1_write_4(sc, VIRTIO_MMIO_HOST_FEATURES_SEL, 0);
	host_features |= vtmmio_v1_read_4(sc, VIRTIO_MMIO_HOST_FEATURES);

	vtmmio_v1_describe_features(sc, "host", host_features);

	child_features |= VIRTIO_F_VERSION_1;
	child_features |= host_features & VIRTIO_F_RING_RESET;

	features = virtio_v1_filter_transport_features(host_features & child_features);
	sc->vtmmio_features = features;
	vtmmio_v1_describe_features(sc, "negotiated", features);

	vtmmio_v1_write_4(sc, VIRTIO_MMIO_GUEST_FEATURES_SEL, 1);
	vtmmio_v1_write_4(sc, VIRTIO_MMIO_GUEST_FEATURES, (uint32_t)(features >> 32));
	vtmmio_v1_write_4(sc, VIRTIO_MMIO_GUEST_FEATURES_SEL, 0);
	vtmmio_v1_write_4(sc, VIRTIO_MMIO_GUEST_FEATURES, (uint32_t)features);

	return (features);
}

static int
vtmmio_v1_finalize_features(device_t dev)
{
	struct vtmmio_v1_softc *sc = device_get_softc(dev);

	if ((sc->vtmmio_features & VIRTIO_F_VERSION_1) == 0) {
		device_printf(dev, "device did not negotiate VIRTIO_F_VERSION_1\n");
		return (ENOTSUP);
	}

	vtmmio_v1_set_status(sc, VIRTIO_CONFIG_S_FEATURES_OK);
	if ((vtmmio_v1_get_status(sc) & VIRTIO_CONFIG_S_FEATURES_OK) == 0) {
		device_printf(dev, "desired features were not accepted\n");
		return (ENOTSUP);
	}

	return (0);
}

static bool
vtmmio_v1_with_feature(device_t dev, uint64_t feature)
{
	struct vtmmio_v1_softc *sc = device_get_softc(dev);

	return ((sc->vtmmio_features & feature) != 0);
}

static int
vtmmio_v1_alloc_virtqueues(device_t dev, int nvqs,
    struct vq_alloc_info *vq_info)
{
	struct vtmmio_v1_softc *sc = device_get_softc(dev);
	struct vtmmio_v1_virtqueue *vqx;
	struct vq_alloc_info *info;
	struct virtqueue *vq;
	uint16_t size;
	int idx, error;

	if (sc->vtmmio_nvqs != 0)
		return (EALREADY);
	if (nvqs <= 0)
		return (EINVAL);

	sc->vtmmio_vqs = kmalloc(nvqs * sizeof(*sc->vtmmio_vqs),
	    M_DEVBUF, M_WAITOK | M_ZERO);

	error = 0;
	for (idx = 0; idx < nvqs; idx++) {
		vqx = &sc->vtmmio_vqs[idx];
		info = &vq_info[idx];

		vtmmio_v1_select_virtqueue(sc, idx);
		if (vtmmio_v1_read_4(sc, VIRTIO_MMIO_QUEUE_READY) != 0) {
			device_printf(dev, "virtqueue %d already ready\n", idx);
			error = EBUSY;
			break;
		}
		size = vtmmio_v1_read_vq_size(sc);

		error = virtio_v1_virtqueue_alloc(dev, idx, size,
		    VIRTIO_MMIO_QUEUE_NOTIFY, VIRTIO_MMIO_VRING_ALIGN,
		    ~(vm_paddr_t)0, info, &vq);
		if (error != 0) {
			device_printf(dev, "cannot allocate virtqueue %d: %d\n",
			    idx, error);
			break;
		}

		vtmmio_v1_set_virtqueue(sc, vq);
		vqx->vtv_vq = vq;
		vqx->vtv_no_intr = info->vqai_intr == NULL;
		sc->vtmmio_nvqs++;
	}

	if (error != 0) {
		vtmmio_v1_free_virtqueues(sc);
		return (error);
	}

	for (idx = 0; idx < nvqs; idx++)
		*vq_info[idx].vqai_vq = sc->vtmmio_vqs[idx].vtv_vq;

	return (0);
}

static int
vtmmio_v1_setup_intr(device_t dev, int type)
{
	struct vtmmio_v1_softc *sc = device_get_softc(dev);
	int rid, error;

	if (sc->ih != NULL || sc->irq_res != NULL)
		return (EALREADY);

	rid = 0;
	sc->irq_res = bus_alloc_resource_any(dev, SYS_RES_IRQ, &rid, RF_ACTIVE);
	if (sc->irq_res == NULL) {
		device_printf(dev, "Can't allocate interrupt\n");
		return (ENXIO);
	}
	sc->irq_rid = rid;
	sc->intr_stopped = 0;
	sc->intr_inprog = 0;

	error = bus_setup_intr(dev, sc->irq_res, type | INTR_MPSAFE,
	    vtmmio_v1_vq_intr, sc, &sc->ih, NULL);
	if (error != 0) {
		device_printf(dev, "Can't setup interrupt: %d\n", error);
		bus_release_resource(dev, SYS_RES_IRQ, sc->irq_rid, sc->irq_res);
		sc->irq_res = NULL;
		sc->irq_rid = 0;
		return (error);
	}

	vtmmio_v1_enable_virtqueues(sc);
	return (0);
}

static void
vtmmio_v1_stop(device_t dev)
{
	vtmmio_v1_reset(device_get_softc(dev));
}

static int
vtmmio_v1_reinit(device_t dev, uint64_t features)
{
	struct vtmmio_v1_softc *sc = device_get_softc(dev);
	struct virtqueue *vq;
	uint16_t size;
	int idx, error;

	if (vtmmio_v1_get_status(sc) != VIRTIO_CONFIG_STATUS_RESET)
		vtmmio_v1_reset(sc);

	vtmmio_v1_set_status(sc, VIRTIO_CONFIG_STATUS_ACK);
	vtmmio_v1_set_status(sc, VIRTIO_CONFIG_STATUS_DRIVER);

	vtmmio_v1_negotiate_features(dev, features);
	error = vtmmio_v1_finalize_features(dev);
	if (error != 0) {
		device_printf(dev, "cannot finalize features during reinit\n");
		vtmmio_v1_set_status(sc, VIRTIO_CONFIG_STATUS_FAILED);
		return (error);
	}

	for (idx = 0; idx < sc->vtmmio_nvqs; idx++) {
		vq = sc->vtmmio_vqs[idx].vtv_vq;
		KASSERT(vq != NULL, ("%s: vq %d not allocated", __func__, idx));

		vtmmio_v1_select_virtqueue(sc, idx);
		if (vtmmio_v1_read_4(sc, VIRTIO_MMIO_QUEUE_READY) != 0) {
			error = EBUSY;
			goto fail;
		}
		size = vtmmio_v1_read_vq_size(sc);
		error = virtio_v1_virtqueue_reinit(vq, size);
		if (error != 0)
			goto fail;
		vtmmio_v1_set_virtqueue(sc, vq);
	}

	return (0);

fail:
	vtmmio_v1_set_status(sc, VIRTIO_CONFIG_STATUS_FAILED);
	return (error);
}

static void
vtmmio_v1_reinit_complete(device_t dev)
{
	struct vtmmio_v1_softc *sc = device_get_softc(dev);

	vtmmio_v1_enable_virtqueues(sc);
	vtmmio_v1_set_status(sc, VIRTIO_CONFIG_STATUS_DRIVER_OK);
}

static void
vtmmio_v1_notify_virtqueue(device_t dev, uint16_t queue, bus_size_t offset)
{
	struct vtmmio_v1_softc *sc = device_get_softc(dev);

	KASSERT(offset == VIRTIO_MMIO_QUEUE_NOTIFY,
	    ("%s: unexpected notify offset %#jx", __func__, (uintmax_t)offset));
	vtmmio_v1_write_4(sc, offset, queue);
}

static int
vtmmio_v1_config_generation(device_t dev)
{
	struct vtmmio_v1_softc *sc = device_get_softc(dev);

	return (vtmmio_v1_read_4(sc, VIRTIO_MMIO_CONFIG_GENERATION));
}

static void
vtmmio_v1_check_dev_config(struct vtmmio_v1_softc *sc, bus_size_t offset,
    int length, const char *func)
{
	u_long cfg_len;

	cfg_len = rman_get_size(sc->mem_res) - VIRTIO_MMIO_CONFIG;
	if (length <= 0 || offset > cfg_len ||
	    (bus_size_t)length > cfg_len - offset) {
		panic("%s: device %s config access out of bounds "
		    "(off %ju len %d cfg_len %lu)",
		    func, device_get_nameunit(sc->dev), (uintmax_t)offset,
		    length, cfg_len);
	}
}

static void
vtmmio_v1_read_dev_config(device_t dev, bus_size_t offset, void *dst,
    int length)
{
	struct vtmmio_v1_softc *sc = device_get_softc(dev);
	bus_size_t off = VIRTIO_MMIO_CONFIG + offset;
	uint32_t val0, val1;
	int gen;

	vtmmio_v1_check_dev_config(sc, offset, length, __func__);

	switch (length) {
	case 1:
		*(uint8_t *)dst = bus_read_1(sc->mem_res, off);
		break;
	case 2:
		KASSERT((offset & 1) == 0,
		    ("%s: unaligned 16-bit read at %#jx", __func__,
		    (uintmax_t)offset));
		*(uint16_t *)dst = le16toh(bus_read_2(sc->mem_res, off));
		break;
	case 4:
		KASSERT((offset & 3) == 0,
		    ("%s: unaligned 32-bit read at %#jx", __func__,
		    (uintmax_t)offset));
		*(uint32_t *)dst = le32toh(bus_read_4(sc->mem_res, off));
		break;
	case 8:
		KASSERT((offset & 3) == 0,
		    ("%s: unaligned 64-bit read at %#jx", __func__,
		    (uintmax_t)offset));
		do {
			gen = vtmmio_v1_config_generation(dev);
			val0 = le32toh(bus_read_4(sc->mem_res, off));
			val1 = le32toh(bus_read_4(sc->mem_res, off + 4));
		} while (gen != vtmmio_v1_config_generation(dev));
		*(uint64_t *)dst = ((uint64_t)val1 << 32) | val0;
		break;
	default:
		panic("%s: invalid length %d", __func__, length);
	}
}

static void
vtmmio_v1_write_dev_config(device_t dev, bus_size_t offset, const void *src,
    int length)
{
	struct vtmmio_v1_softc *sc = device_get_softc(dev);
	bus_size_t off = VIRTIO_MMIO_CONFIG + offset;
	uint64_t val64;

	vtmmio_v1_check_dev_config(sc, offset, length, __func__);

	switch (length) {
	case 1:
		bus_write_1(sc->mem_res, off, *(const uint8_t *)src);
		break;
	case 2:
		KASSERT((offset & 1) == 0,
		    ("%s: unaligned 16-bit write at %#jx", __func__,
		    (uintmax_t)offset));
		bus_write_2(sc->mem_res, off, htole16(*(const uint16_t *)src));
		break;
	case 4:
		KASSERT((offset & 3) == 0,
		    ("%s: unaligned 32-bit write at %#jx", __func__,
		    (uintmax_t)offset));
		bus_write_4(sc->mem_res, off, htole32(*(const uint32_t *)src));
		break;
	case 8:
		KASSERT((offset & 3) == 0,
		    ("%s: unaligned 64-bit write at %#jx", __func__,
		    (uintmax_t)offset));
		val64 = *(const uint64_t *)src;
		bus_write_4(sc->mem_res, off, htole32((uint32_t)val64));
		bus_write_4(sc->mem_res, off + 4, htole32((uint32_t)(val64 >> 32)));
		break;
	default:
		panic("%s: invalid length %d", __func__, length);
	}
}

static device_method_t vtmmio_v1_methods[] = {
	/* Device interface. */
	DEVMETHOD(device_probe,			  vtmmio_v1_probe),
	DEVMETHOD(device_attach,		  vtmmio_v1_attach),
	DEVMETHOD(device_detach,		  vtmmio_v1_detach),
	DEVMETHOD(device_suspend,		  bus_generic_suspend),
	DEVMETHOD(device_resume,		  bus_generic_resume),
	DEVMETHOD(device_shutdown,		  vtmmio_v1_shutdown),

	/* Bus interface. */
	DEVMETHOD(bus_driver_added,		  vtmmio_v1_driver_added),
	DEVMETHOD(bus_child_detached,		  vtmmio_v1_child_detached),
	DEVMETHOD(bus_read_ivar,		  vtmmio_v1_read_ivar),
	DEVMETHOD(bus_write_ivar,		  vtmmio_v1_write_ivar),

	/* VirtIO bus interface. */
	DEVMETHOD(virtio_v1_bus_negotiate_features,  vtmmio_v1_negotiate_features),
	DEVMETHOD(virtio_v1_bus_finalize_features,   vtmmio_v1_finalize_features),
	DEVMETHOD(virtio_v1_bus_with_feature,	     vtmmio_v1_with_feature),
	DEVMETHOD(virtio_v1_bus_alloc_virtqueues,    vtmmio_v1_alloc_virtqueues),
	DEVMETHOD(virtio_v1_bus_setup_intr,	     vtmmio_v1_setup_intr),
	DEVMETHOD(virtio_v1_bus_stop,		     vtmmio_v1_stop),
	DEVMETHOD(virtio_v1_bus_reinit,		     vtmmio_v1_reinit),
	DEVMETHOD(virtio_v1_bus_reinit_complete,     vtmmio_v1_reinit_complete),
	DEVMETHOD(virtio_v1_bus_notify_vq,	     vtmmio_v1_notify_virtqueue),
	DEVMETHOD(virtio_v1_bus_config_generation,   vtmmio_v1_config_generation),
	DEVMETHOD(virtio_v1_bus_read_device_config,  vtmmio_v1_read_dev_config),
	DEVMETHOD(virtio_v1_bus_write_device_config, vtmmio_v1_write_dev_config),

	DEVMETHOD_END
};

static driver_t vtmmio_v1_driver = {
	"virtio_mmio_modern",
	vtmmio_v1_methods,
	sizeof(struct vtmmio_v1_softc)
};

static devclass_t vtmmio_v1_devclass;

DRIVER_MODULE(virtio_mmio_modern, nexus, vtmmio_v1_driver, vtmmio_v1_devclass,
    NULL, NULL);
MODULE_DEPEND(virtio_mmio_modern, virtio, 1, 1, 1);
