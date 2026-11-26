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
 * VirtIO MMIO interface (version 2 / VirtIO 1.0 modern transport).
 * Ported from FreeBSD's virtio_mmio.c and scoped to version 2 so legacy
 * VirtIO MMIO v1 devices remain handled by virtio_mmio.c.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/module.h>
#include <sys/malloc.h>
#include <sys/rman.h>
#include <sys/endian.h>

#include <dev/virtual/virtio/virtio/virtio_v1.h>
#include <dev/virtual/virtio/virtio/virtqueue_v1.h>
#include <dev/virtual/virtio/mmio/virtio_mmio.h>

#include "virtio_v1_bus_if.h"
#include "virtio_v1_if.h"

struct vtmmio_v1_virtqueue {
	struct virtqueue	*vtv_vq;
	int			 vtv_no_intr;
};

struct vtmmio_v1_softc {
	device_t			 dev;
	struct resource			*res[2];

	uint64_t			 vtmmio_features;
	uint32_t			 vtmmio_flags;
	uint32_t			 vtmmio_version;

	/* This "bus" will only ever have one child. */
	device_t			 vtmmio_child_dev;
	struct virtio_feature_desc	*vtmmio_child_feat_desc;

	int				 vtmmio_nvqs;
	struct vtmmio_v1_virtqueue	*vtmmio_vqs;
	void				*ih;
};

static int	vtmmio_v1_probe(device_t);
static int	vtmmio_v1_attach(device_t);
static int	vtmmio_v1_detach(device_t);
static int	vtmmio_v1_suspend(device_t);
static int	vtmmio_v1_resume(device_t);
static int	vtmmio_v1_shutdown(device_t);
static void	vtmmio_v1_driver_added(device_t, driver_t *);
static void	vtmmio_v1_child_detached(device_t, device_t);
static int	vtmmio_v1_read_ivar(device_t, device_t, int, uintptr_t *);
static int	vtmmio_v1_write_ivar(device_t, device_t, int, uintptr_t);
static uint64_t	vtmmio_v1_negotiate_features(device_t, uint64_t);
static int	vtmmio_v1_finalize_features(device_t);
static bool	vtmmio_v1_with_feature(device_t, uint64_t);
static void	vtmmio_v1_set_virtqueue(struct vtmmio_v1_softc *sc,
		    struct virtqueue *vq, uint32_t size);
static int	vtmmio_v1_alloc_virtqueues(device_t, int,
		    struct vq_alloc_info *);
static int	vtmmio_v1_setup_intr(device_t, int);
static void	vtmmio_v1_stop(device_t);
static int	vtmmio_v1_reinit(device_t, uint64_t);
static void	vtmmio_v1_reinit_complete(device_t);
static void	vtmmio_v1_notify_virtqueue(device_t, uint16_t, bus_size_t);
static int	vtmmio_v1_config_generation(device_t);
static uint8_t	vtmmio_v1_get_status(device_t);
static void	vtmmio_v1_set_status(device_t, uint8_t);
static void	vtmmio_v1_read_dev_config(device_t, bus_size_t, void *, int);
static uint64_t	vtmmio_v1_read_dev_config_8(struct vtmmio_v1_softc *,
		    bus_size_t);
static void	vtmmio_v1_write_dev_config(device_t, bus_size_t,
		    const void *, int);
static void	vtmmio_v1_describe_features(struct vtmmio_v1_softc *,
		    const char *, uint64_t);
static void	vtmmio_v1_probe_and_attach_child(struct vtmmio_v1_softc *);
static int	vtmmio_v1_reinit_virtqueue(struct vtmmio_v1_softc *, int);
static void	vtmmio_v1_free_interrupts(struct vtmmio_v1_softc *);
static void	vtmmio_v1_free_virtqueues(struct vtmmio_v1_softc *);
static void	vtmmio_v1_release_child_resources(struct vtmmio_v1_softc *);
static void	vtmmio_v1_reset(struct vtmmio_v1_softc *);
static void	vtmmio_v1_select_virtqueue(struct vtmmio_v1_softc *, int);
static void	vtmmio_v1_vq_intr(void *);

/*
 * I/O port read/write wrappers.
 */
#define vtmmio_v1_write_config_1(sc, o, v)				\
	bus_write_1((sc)->res[0], (o), (v))
#define vtmmio_v1_write_config_2(sc, o, v)				\
	bus_write_2((sc)->res[0], (o), (v))
#define vtmmio_v1_write_config_4(sc, o, v)				\
	bus_write_4((sc)->res[0], (o), (v))

#define vtmmio_v1_read_config_1(sc, o) \
	bus_read_1((sc)->res[0], (o))
#define vtmmio_v1_read_config_2(sc, o) \
	bus_read_2((sc)->res[0], (o))
#define vtmmio_v1_read_config_4(sc, o) \
	bus_read_4((sc)->res[0], (o))

static device_method_t vtmmio_v1_methods[] = {
	/* Device interface. */
	DEVMETHOD(device_probe,			  vtmmio_v1_probe),
	DEVMETHOD(device_attach,		  vtmmio_v1_attach),
	DEVMETHOD(device_detach,		  vtmmio_v1_detach),
	DEVMETHOD(device_suspend,		  vtmmio_v1_suspend),
	DEVMETHOD(device_resume,		  vtmmio_v1_resume),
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

driver_t vtmmio_v1_root_driver = {
	"virtio_mmio_modern",
	vtmmio_v1_methods,
	sizeof(struct vtmmio_v1_softc)
};

static devclass_t vtmmio_v1_devclass;

DRIVER_MODULE(virtio_mmio_modern, nexus, vtmmio_v1_root_driver,
    vtmmio_v1_devclass, NULL, NULL);

static int
vtmmio_v1_probe(device_t dev)
{
	struct vtmmio_v1_softc *sc;
	int rid;
	uint32_t magic, version;

	sc = device_get_softc(dev);

	rid = 0;
	sc->res[0] = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid,
	    RF_ACTIVE);
	if (sc->res[0] == NULL) {
		device_printf(dev, "Cannot allocate memory window.\n");
		return (ENXIO);
	}

	magic = vtmmio_v1_read_config_4(sc, VIRTIO_MMIO_MAGIC_VALUE);
	if (magic != VIRTIO_MMIO_MAGIC_VIRT) {
		device_printf(dev, "Bad magic value %#x\n", magic);
		bus_release_resource(dev, SYS_RES_MEMORY, rid, sc->res[0]);
		sc->res[0] = NULL;
		return (ENXIO);
	}

	version = vtmmio_v1_read_config_4(sc, VIRTIO_MMIO_VERSION);
	if (version != 2) {
		bus_release_resource(dev, SYS_RES_MEMORY, rid, sc->res[0]);
		sc->res[0] = NULL;
		return (ENXIO);
	}

	if (vtmmio_v1_read_config_4(sc, VIRTIO_MMIO_DEVICE_ID) == 0) {
		bus_release_resource(dev, SYS_RES_MEMORY, rid, sc->res[0]);
		sc->res[0] = NULL;
		return (ENXIO);
	}

	bus_release_resource(dev, SYS_RES_MEMORY, rid, sc->res[0]);
	sc->res[0] = NULL;

	device_set_desc(dev, "VirtIO MMIO (modern) adapter");
	return (BUS_PROBE_DEFAULT);
}

static int
vtmmio_v1_setup_intr(device_t dev, int type)
{
	struct vtmmio_v1_softc *sc;
	int rid;

	sc = device_get_softc(dev);

	rid = 0;
	sc->res[1] = bus_alloc_resource_any(dev, SYS_RES_IRQ, &rid,
	    RF_ACTIVE);
	if (!sc->res[1]) {
		device_printf(dev, "Can't allocate interrupt\n");
		return (ENXIO);
	}

	if (bus_setup_intr(dev, sc->res[1], type,
	    vtmmio_v1_vq_intr, sc, &sc->ih, NULL)) {
		device_printf(dev, "Can't setup the interrupt\n");
		bus_release_resource(dev, SYS_RES_IRQ, 0, sc->res[1]);
		sc->res[1] = NULL;
		return (ENXIO);
	}

	return (0);
}

static int
vtmmio_v1_attach(device_t dev)
{
	struct vtmmio_v1_softc *sc;
	device_t child;
	int rid;

	sc = device_get_softc(dev);
	sc->dev = dev;

	rid = 0;
	sc->res[0] = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid,
	    RF_ACTIVE);
	if (sc->res[0] == NULL) {
		device_printf(dev, "Cannot allocate memory window.\n");
		return (ENXIO);
	}

	sc->vtmmio_version = vtmmio_v1_read_config_4(sc, VIRTIO_MMIO_VERSION);

	vtmmio_v1_reset(sc);

	/* Tell the host we've noticed this device. */
	vtmmio_v1_set_status(dev, VIRTIO_CONFIG_STATUS_ACK);

	if ((child = device_add_child(dev, NULL, -1)) == NULL) {
		device_printf(dev, "Cannot create child device.\n");
		vtmmio_v1_set_status(dev, VIRTIO_CONFIG_STATUS_FAILED);
		vtmmio_v1_detach(dev);
		return (ENOMEM);
	}

	sc->vtmmio_child_dev = child;
	vtmmio_v1_probe_and_attach_child(sc);

	return (0);
}

static int
vtmmio_v1_detach(device_t dev)
{
	struct vtmmio_v1_softc *sc;
	device_t child;
	int error;

	sc = device_get_softc(dev);

	if ((child = sc->vtmmio_child_dev) != NULL) {
		error = device_delete_child(dev, child);
		if (error)
			return (error);
		sc->vtmmio_child_dev = NULL;
	}

	vtmmio_v1_reset(sc);
	vtmmio_v1_release_child_resources(sc);

	if (sc->res[0] != NULL) {
		bus_release_resource(dev, SYS_RES_MEMORY, 0,
		    sc->res[0]);
		sc->res[0] = NULL;
	}

	return (0);
}

static int
vtmmio_v1_suspend(device_t dev)
{

	return (bus_generic_suspend(dev));
}

static int
vtmmio_v1_resume(device_t dev)
{

	return (bus_generic_resume(dev));
}

static int
vtmmio_v1_shutdown(device_t dev)
{

	(void) bus_generic_shutdown(dev);

	/* Forcibly stop the host device. */
	vtmmio_v1_stop(dev);

	return (0);
}

static void
vtmmio_v1_driver_added(device_t dev, driver_t *driver)
{
	struct vtmmio_v1_softc *sc;

	sc = device_get_softc(dev);

	vtmmio_v1_probe_and_attach_child(sc);
}

static void
vtmmio_v1_child_detached(device_t dev, device_t child)
{
	struct vtmmio_v1_softc *sc;

	sc = device_get_softc(dev);

	vtmmio_v1_reset(sc);
	vtmmio_v1_release_child_resources(sc);
}

static int
vtmmio_v1_read_ivar(device_t dev, device_t child, int index, uintptr_t *result)
{
	struct vtmmio_v1_softc *sc;

	sc = device_get_softc(dev);

	if (sc->vtmmio_child_dev != child)
		return (ENOENT);

	switch (index) {
	case VIRTIO_IVAR_DEVTYPE:
	case VIRTIO_IVAR_SUBDEVICE:
		*result = vtmmio_v1_read_config_4(sc, VIRTIO_MMIO_DEVICE_ID);
		break;
	case VIRTIO_IVAR_VENDOR:
		*result = vtmmio_v1_read_config_4(sc, VIRTIO_MMIO_VENDOR_ID);
		break;
	case VIRTIO_IVAR_SUBVENDOR:
	case VIRTIO_IVAR_DEVICE:
		/*
		 * Dummy value for fields not present in this bus.  Used by
		 * bus-agnostic diagnostics and child queries.
		 */
		*result = 0;
		break;
	case VIRTIO_IVAR_MODERN:
		*result = sc->vtmmio_version > 1;
		break;
	default:
		return (ENOENT);
	}

	return (0);
}

static int
vtmmio_v1_write_ivar(device_t dev, device_t child, int index, uintptr_t value)
{
	struct vtmmio_v1_softc *sc;

	sc = device_get_softc(dev);

	if (sc->vtmmio_child_dev != child)
		return (ENOENT);

	switch (index) {
	case VIRTIO_IVAR_FEATURE_DESC:
		sc->vtmmio_child_feat_desc = (void *) value;
		break;
	default:
		return (ENOENT);
	}

	return (0);
}

static uint64_t
vtmmio_v1_negotiate_features(device_t dev, uint64_t child_features)
{
	struct vtmmio_v1_softc *sc;
	uint64_t host_features, features;

	sc = device_get_softc(dev);

	if (sc->vtmmio_version > 1) {
		child_features |= VIRTIO_F_VERSION_1;
	}

	vtmmio_v1_write_config_4(sc, VIRTIO_MMIO_HOST_FEATURES_SEL, 1);
	host_features = vtmmio_v1_read_config_4(sc, VIRTIO_MMIO_HOST_FEATURES);
	host_features <<= 32;

	vtmmio_v1_write_config_4(sc, VIRTIO_MMIO_HOST_FEATURES_SEL, 0);
	host_features |= vtmmio_v1_read_config_4(sc, VIRTIO_MMIO_HOST_FEATURES);

	vtmmio_v1_describe_features(sc, "host", host_features);

	/*
	 * Limit negotiated features to what the driver, virtqueue, and
	 * host all support.
	 */
	features = host_features & child_features;
	features = virtio_v1_filter_transport_features(features);
	sc->vtmmio_features = features;

	vtmmio_v1_describe_features(sc, "negotiated", features);

	vtmmio_v1_write_config_4(sc, VIRTIO_MMIO_GUEST_FEATURES_SEL, 1);
	vtmmio_v1_write_config_4(sc, VIRTIO_MMIO_GUEST_FEATURES,
	    features >> 32);

	vtmmio_v1_write_config_4(sc, VIRTIO_MMIO_GUEST_FEATURES_SEL, 0);
	vtmmio_v1_write_config_4(sc, VIRTIO_MMIO_GUEST_FEATURES, features);

	return (features);
}

static int
vtmmio_v1_finalize_features(device_t dev)
{
	struct vtmmio_v1_softc *sc;
	uint8_t status;

	sc = device_get_softc(dev);

	if (sc->vtmmio_version > 1) {
		/*
		 * Must re-read the status after setting it to verify the
		 * negotiated features were accepted by the device.
		 */
		vtmmio_v1_set_status(dev, VIRTIO_CONFIG_S_FEATURES_OK);

		status = vtmmio_v1_get_status(dev);
		if ((status & VIRTIO_CONFIG_S_FEATURES_OK) == 0) {
			device_printf(dev, "desired features were not accepted\n");
			return (ENOTSUP);
		}
	}

	return (0);
}

static bool
vtmmio_v1_with_feature(device_t dev, uint64_t feature)
{
	struct vtmmio_v1_softc *sc;

	sc = device_get_softc(dev);

	return ((sc->vtmmio_features & feature) != 0);
}

static void
vtmmio_v1_set_virtqueue(struct vtmmio_v1_softc *sc, struct virtqueue *vq,
    uint32_t size)
{
	vm_paddr_t paddr;

	vtmmio_v1_write_config_4(sc, VIRTIO_MMIO_QUEUE_NUM, size);

	paddr = virtio_v1_virtqueue_desc_paddr(vq);
	vtmmio_v1_write_config_4(sc, VIRTIO_MMIO_QUEUE_DESC_LOW, paddr);
	vtmmio_v1_write_config_4(sc, VIRTIO_MMIO_QUEUE_DESC_HIGH,
	    ((uint64_t)paddr) >> 32);

	paddr = virtio_v1_virtqueue_avail_paddr(vq);
	vtmmio_v1_write_config_4(sc, VIRTIO_MMIO_QUEUE_AVAIL_LOW, paddr);
	vtmmio_v1_write_config_4(sc, VIRTIO_MMIO_QUEUE_AVAIL_HIGH,
	    ((uint64_t)paddr) >> 32);

	paddr = virtio_v1_virtqueue_used_paddr(vq);
	vtmmio_v1_write_config_4(sc, VIRTIO_MMIO_QUEUE_USED_LOW, paddr);
	vtmmio_v1_write_config_4(sc, VIRTIO_MMIO_QUEUE_USED_HIGH,
	    ((uint64_t)paddr) >> 32);

	vtmmio_v1_write_config_4(sc, VIRTIO_MMIO_QUEUE_READY, 1);
}

static int
vtmmio_v1_alloc_virtqueues(device_t dev, int nvqs,
    struct vq_alloc_info *vq_info)
{
	struct vtmmio_v1_virtqueue *vqx;
	struct vq_alloc_info *info;
	struct vtmmio_v1_softc *sc;
	struct virtqueue *vq;
	uint32_t size;
	int idx, error;

	sc = device_get_softc(dev);

	if (sc->vtmmio_nvqs != 0)
		return (EALREADY);
	if (nvqs <= 0)
		return (EINVAL);

	sc->vtmmio_vqs = kmalloc(nvqs * sizeof(struct vtmmio_v1_virtqueue),
	    M_DEVBUF, M_NOWAIT | M_ZERO);
	if (sc->vtmmio_vqs == NULL)
		return (ENOMEM);

	error = 0;
	for (idx = 0; idx < nvqs; idx++) {
		vqx = &sc->vtmmio_vqs[idx];
		info = &vq_info[idx];

		vtmmio_v1_select_virtqueue(sc, idx);
		size = vtmmio_v1_read_config_4(sc, VIRTIO_MMIO_QUEUE_NUM_MAX);

		error = virtio_v1_virtqueue_alloc(dev, idx, size,
		    VIRTIO_MMIO_QUEUE_NOTIFY, VIRTIO_MMIO_VRING_ALIGN,
		    ~(vm_paddr_t)0, info, &vq);
		if (error) {
			device_printf(dev,
			    "cannot allocate virtqueue %d: %d\n",
			    idx, error);
			break;
		}

		vtmmio_v1_set_virtqueue(sc, vq, size);

		vqx->vtv_vq = *info->vqai_vq = vq;
		vqx->vtv_no_intr = info->vqai_intr == NULL;

		sc->vtmmio_nvqs++;
	}

	if (error)
		vtmmio_v1_free_virtqueues(sc);

	return (error);
}

static void
vtmmio_v1_stop(device_t dev)
{

	vtmmio_v1_reset(device_get_softc(dev));
}

static int
vtmmio_v1_reinit(device_t dev, uint64_t features)
{
	struct vtmmio_v1_softc *sc;
	int idx, error;

	sc = device_get_softc(dev);

	if (vtmmio_v1_get_status(dev) != VIRTIO_CONFIG_STATUS_RESET)
		vtmmio_v1_stop(dev);

	/*
	 * Quickly drive the status through ACK and DRIVER. The device
	 * does not become usable again until vtmmio_v1_reinit_complete().
	 */
	vtmmio_v1_set_status(dev, VIRTIO_CONFIG_STATUS_ACK);
	vtmmio_v1_set_status(dev, VIRTIO_CONFIG_STATUS_DRIVER);

	/*
	 * TODO: Check that features are not added as to what was
	 * originally negotiated.
	 */
	vtmmio_v1_negotiate_features(dev, features);
	error = vtmmio_v1_finalize_features(dev);
	if (error) {
		device_printf(dev, "cannot finalize features during reinit\n");
		return (error);
	}

	for (idx = 0; idx < sc->vtmmio_nvqs; idx++) {
		error = vtmmio_v1_reinit_virtqueue(sc, idx);
		if (error)
			return (error);
	}

	return (0);
}

static void
vtmmio_v1_reinit_complete(device_t dev)
{

	vtmmio_v1_set_status(dev, VIRTIO_CONFIG_STATUS_DRIVER_OK);
}

static void
vtmmio_v1_notify_virtqueue(device_t dev, uint16_t queue, bus_size_t offset)
{
	struct vtmmio_v1_softc *sc;

	sc = device_get_softc(dev);
	KASSERT(offset == VIRTIO_MMIO_QUEUE_NOTIFY,
	    ("%s: unexpected notify offset %#jx", __func__, (uintmax_t)offset));

	vtmmio_v1_write_config_4(sc, offset, queue);
}

static int
vtmmio_v1_config_generation(device_t dev)
{
	struct vtmmio_v1_softc *sc;
	uint32_t gen;

	sc = device_get_softc(dev);

	if (sc->vtmmio_version > 1)
		gen = vtmmio_v1_read_config_4(sc,
		    VIRTIO_MMIO_CONFIG_GENERATION);
	else
		gen = 0;

	return (gen);
}

static uint8_t
vtmmio_v1_get_status(device_t dev)
{
	struct vtmmio_v1_softc *sc;

	sc = device_get_softc(dev);

	return (vtmmio_v1_read_config_4(sc, VIRTIO_MMIO_STATUS));
}

static void
vtmmio_v1_set_status(device_t dev, uint8_t status)
{
	struct vtmmio_v1_softc *sc;

	sc = device_get_softc(dev);

	if (status != VIRTIO_CONFIG_STATUS_RESET)
		status |= vtmmio_v1_get_status(dev);

	vtmmio_v1_write_config_4(sc, VIRTIO_MMIO_STATUS, status);
}

static void
vtmmio_v1_read_dev_config(device_t dev, bus_size_t offset,
    void *dst, int length)
{
	struct vtmmio_v1_softc *sc;
	bus_size_t off;

	sc = device_get_softc(dev);
	off = VIRTIO_MMIO_CONFIG + offset;

	/*
	 * The non-legacy MMIO specification adds the following restriction:
	 *
	 *   4.2.2.2: For the device-specific configuration space, the driver
	 *   MUST use 8 bit wide accesses for 8 bit wide fields, 16 bit wide
	 *   and aligned accesses for 16 bit wide fields and 32 bit wide and
	 *   aligned accesses for 32 and 64 bit wide fields.
	 *
	 * The endianness also varies between non-legacy and legacy:
	 *
	 *   2.4: Note: The device configuration space uses the little-endian
	 *   format for multi-byte fields.
	 */
	switch (length) {
	case 1:
		*(uint8_t *)dst = vtmmio_v1_read_config_1(sc, off);
		break;
	case 2:
		*(uint16_t *)dst =
		    le16toh(vtmmio_v1_read_config_2(sc, off));
		break;
	case 4:
		*(uint32_t *)dst =
		    le32toh(vtmmio_v1_read_config_4(sc, off));
		break;
	case 8:
		*(uint64_t *)dst = vtmmio_v1_read_dev_config_8(sc, off);
		break;
	default:
		panic("%s: invalid length %d\n", __func__, length);
	}
}

static uint64_t
vtmmio_v1_read_dev_config_8(struct vtmmio_v1_softc *sc, bus_size_t off)
{
	device_t dev;
	int gen;
	uint32_t val0, val1;

	dev = sc->dev;

	do {
		gen = vtmmio_v1_config_generation(dev);
		val0 = le32toh(vtmmio_v1_read_config_4(sc, off));
		val1 = le32toh(vtmmio_v1_read_config_4(sc, off + 4));
	} while (gen != vtmmio_v1_config_generation(dev));

	return (((uint64_t) val1 << 32) | val0);
}

static void
vtmmio_v1_write_dev_config(device_t dev, bus_size_t offset,
    const void *src, int length)
{
	struct vtmmio_v1_softc *sc;
	bus_size_t off;

	sc = device_get_softc(dev);
	off = VIRTIO_MMIO_CONFIG + offset;

	/*
	 * The non-legacy MMIO specification adds size and alignment
	 * restrictions. It also changes the endianness from native-endian to
	 * little-endian. See vtmmio_v1_read_dev_config.
	 */
	switch (length) {
	case 1:
		vtmmio_v1_write_config_1(sc, off, *(const uint8_t *)src);
		break;
	case 2:
		vtmmio_v1_write_config_2(sc, off,
		    htole16(*(const uint16_t *)src));
		break;
	case 4:
		vtmmio_v1_write_config_4(sc, off,
		    htole32(*(const uint32_t *)src));
		break;
	case 8:
		vtmmio_v1_write_config_4(sc, off,
		    htole32(*(const uint64_t *)src));
		vtmmio_v1_write_config_4(sc, off + 4,
		    htole32((*(const uint64_t *)src) >> 32));
		break;
	default:
		panic("%s: invalid length %d\n", __func__, length);
	}
}

static void
vtmmio_v1_describe_features(struct vtmmio_v1_softc *sc, const char *msg,
    uint64_t features)
{
	device_t dev, child;

	dev = sc->dev;
	child = sc->vtmmio_child_dev;

	if (device_is_attached(child) || bootverbose == 0)
		return;

	virtio_v1_describe(dev, msg, features, sc->vtmmio_child_feat_desc);
}

static void
vtmmio_v1_probe_and_attach_child(struct vtmmio_v1_softc *sc)
{
	device_t dev, child;
	int error;

	dev = sc->dev;
	child = sc->vtmmio_child_dev;

	if (child == NULL)
		return;

	if (device_get_state(child) != DS_NOTPRESENT)
		return;

	vtmmio_v1_set_status(dev, VIRTIO_CONFIG_STATUS_DRIVER);
	error = device_probe_and_attach(child);
	if (error != 0 || device_get_state(child) == DS_NOTPRESENT) {
		vtmmio_v1_set_status(dev, VIRTIO_CONFIG_STATUS_FAILED);
		vtmmio_v1_reset(sc);
		vtmmio_v1_release_child_resources(sc);
		/* Reset status for future attempt. */
		vtmmio_v1_set_status(dev, VIRTIO_CONFIG_STATUS_ACK);
	} else {
		vtmmio_v1_set_status(dev, VIRTIO_CONFIG_STATUS_DRIVER_OK);
		error = VIRTIO_V1_ATTACH_COMPLETED(child);
		if (error != 0) {
			device_printf(child, "attach completion failed: %d\n",
			    error);
			error = device_detach(child);
			if (error != 0)
				device_printf(child, "detach failed: %d\n",
				    error);
		}
	}
}

static int
vtmmio_v1_reinit_virtqueue(struct vtmmio_v1_softc *sc, int idx)
{
	struct vtmmio_v1_virtqueue *vqx;
	struct virtqueue *vq;
	int error;
	uint16_t size;

	vqx = &sc->vtmmio_vqs[idx];
	vq = vqx->vtv_vq;

	KASSERT(vq != NULL, ("%s: vq %d not allocated", __func__, idx));

	vtmmio_v1_select_virtqueue(sc, idx);
	size = vtmmio_v1_read_config_4(sc, VIRTIO_MMIO_QUEUE_NUM_MAX);

	error = virtio_v1_virtqueue_reinit(vq, size);
	if (error)
		return (error);

	vtmmio_v1_set_virtqueue(sc, vq, size);

	return (0);
}

static void
vtmmio_v1_free_interrupts(struct vtmmio_v1_softc *sc)
{

	if (sc->ih != NULL) {
		bus_teardown_intr(sc->dev, sc->res[1], sc->ih);
		sc->ih = NULL;
	}

	if (sc->res[1] != NULL) {
		bus_release_resource(sc->dev, SYS_RES_IRQ, 0, sc->res[1]);
		sc->res[1] = NULL;
	}
}

static void
vtmmio_v1_free_virtqueues(struct vtmmio_v1_softc *sc)
{
	struct vtmmio_v1_virtqueue *vqx;
	int idx;

	if (sc->vtmmio_vqs == NULL)
		return;

	for (idx = 0; idx < sc->vtmmio_nvqs; idx++) {
		vqx = &sc->vtmmio_vqs[idx];

		vtmmio_v1_select_virtqueue(sc, idx);
		vtmmio_v1_write_config_4(sc, VIRTIO_MMIO_QUEUE_READY, 0);
		vtmmio_v1_read_config_4(sc, VIRTIO_MMIO_QUEUE_READY);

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
vtmmio_v1_reset(struct vtmmio_v1_softc *sc)
{

	/*
	 * Setting the status to RESET sets the host device to
	 * the original, uninitialized state.
	 */
	vtmmio_v1_set_status(sc->dev, VIRTIO_CONFIG_STATUS_RESET);
}

static void
vtmmio_v1_select_virtqueue(struct vtmmio_v1_softc *sc, int idx)
{

	vtmmio_v1_write_config_4(sc, VIRTIO_MMIO_QUEUE_SEL, idx);
}

static void
vtmmio_v1_vq_intr(void *arg)
{
	struct vtmmio_v1_virtqueue *vqx;
	struct vtmmio_v1_softc *sc;
	struct virtqueue *vq;
	uint32_t status;
	int idx;

	sc = arg;

	status = vtmmio_v1_read_config_4(sc, VIRTIO_MMIO_INTERRUPT_STATUS);
	vtmmio_v1_write_config_4(sc, VIRTIO_MMIO_INTERRUPT_ACK, status);

	/* The config changed */
	if (status & VIRTIO_MMIO_INT_CONFIG)
		if (sc->vtmmio_child_dev != NULL)
			VIRTIO_V1_CONFIG_CHANGE(sc->vtmmio_child_dev);

	/* Notify all virtqueues. */
	if (status & VIRTIO_MMIO_INT_VRING) {
		for (idx = 0; idx < sc->vtmmio_nvqs; idx++) {
			vqx = &sc->vtmmio_vqs[idx];
			if (vqx->vtv_no_intr == 0) {
				vq = vqx->vtv_vq;
				virtio_v1_virtqueue_intr(vq);
			}
		}
	}
}
