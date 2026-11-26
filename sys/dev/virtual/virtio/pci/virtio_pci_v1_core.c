/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2017, Bryan Venteicher <bryanv@FreeBSD.org>
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice unmodified, this list of conditions, and the following
 *    disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/sbuf.h>
#include <sys/sysctl.h>
#include <sys/module.h>
#include <sys/malloc.h>

#include <sys/bus.h>
#include <sys/rman.h>

#include <bus/pci/pcivar.h>
#include <bus/pci/pcireg.h>

#include <dev/virtual/virtio/virtio/virtio_v1.h>
#include <dev/virtual/virtio/virtio/virtqueue_v1.h>
#include <dev/virtual/virtio/pci/virtio_pci_v1.h>
#include <dev/virtual/virtio/pci/virtio_pci_v1_var.h>

#include "virtio_pci_v1_if.h"
#include "virtio_v1_if.h"

static void	vtpci_v1_describe_features(struct vtpci_v1_common *, const char *,
		    uint64_t);
static void	vtpci_v1_free_virtqueues(struct vtpci_v1_common *);
static int	vtpci_v1_reinit_virtqueue(struct vtpci_v1_common *, int);
static void	vtpci_v1_setup_sysctl(struct vtpci_v1_common *);

/*
 * This module contains two drivers:
 *   - virtio_pci for pre-V1 support
 *   - virtio_pci_modern for V1 support
 */

SYSCTL_DECL(_hw_virtio);
SYSCTL_NODE(_hw_virtio, OID_AUTO, pci, CTLFLAG_RD, 0,
    "VirtIO PCI driver parameters");

static uint16_t
vtpci_v1_get_vq_size(struct vtpci_v1_common *cn, int idx)
{
	return (VIRTIO_PCI_V1_GET_VQ_SIZE(cn->vtpci_v1_dev, idx));
}

static bus_size_t
vtpci_v1_get_vq_notify_off(struct vtpci_v1_common *cn, int idx)
{
	return (VIRTIO_PCI_V1_GET_VQ_NOTIFY_OFF(cn->vtpci_v1_dev, idx));
}

static void
vtpci_v1_set_vq(struct vtpci_v1_common *cn, struct virtqueue *vq)
{
	VIRTIO_PCI_V1_SET_VQ(cn->vtpci_v1_dev, vq);
}

static void
vtpci_v1_disable_vq(struct vtpci_v1_common *cn, int idx)
{
	VIRTIO_PCI_V1_DISABLE_VQ(cn->vtpci_v1_dev, idx);
}

void
vtpci_v1_init(struct vtpci_v1_common *cn, device_t dev, bool modern)
{

	cn->vtpci_v1_dev = dev;

	pci_enable_busmaster(dev);

	if (modern)
		cn->vtpci_v1_flags |= VTPCI_FLAG_MODERN;
	if (pci_msi_count(dev) == 0)
		cn->vtpci_v1_flags |= VTPCI_FLAG_NO_MSI;
	if (pci_msix_count(dev) == 0)
		cn->vtpci_v1_flags |= VTPCI_FLAG_NO_MSIX;

	vtpci_v1_setup_sysctl(cn);
}

int
vtpci_v1_add_child(struct vtpci_v1_common *cn)
{
	device_t dev, child;

	dev = cn->vtpci_v1_dev;

	child = device_add_child(dev, NULL, -1);
	if (child == NULL) {
		device_printf(dev, "cannot create child device\n");
		return (ENOMEM);
	}

	cn->vtpci_v1_child_dev = child;

	return (0);
}

int
vtpci_v1_delete_child(struct vtpci_v1_common *cn)
{
	device_t dev;
	int error;

	dev = cn->vtpci_v1_dev;

	error = bus_generic_detach(dev);
	if (error)
		return (error);

	return (0);
}

void
vtpci_v1_child_detached(struct vtpci_v1_common *cn)
{

	vtpci_v1_release_child_resources(cn);

	cn->vtpci_v1_child_feat_desc = NULL;
	cn->vtpci_v1_host_features = 0;
	cn->vtpci_v1_features = 0;
}

int
vtpci_v1_reinit(struct vtpci_v1_common *cn)
{
	int idx, error;

	for (idx = 0; idx < cn->vtpci_v1_nvqs; idx++) {
		error = vtpci_v1_reinit_virtqueue(cn, idx);
		if (error)
			return (error);
	}

	return (0);
}

static void
vtpci_v1_describe_features(struct vtpci_v1_common *cn, const char *msg,
    uint64_t features)
{
	device_t dev, child;

	dev = cn->vtpci_v1_dev;
	child = cn->vtpci_v1_child_dev;

	if (device_is_attached(child) || bootverbose == 0)
		return;

	virtio_v1_describe(dev, msg, features, cn->vtpci_v1_child_feat_desc);
}

uint64_t
vtpci_v1_negotiate_features(struct vtpci_v1_common *cn,
    uint64_t child_features, uint64_t host_features)
{
	uint64_t features;

	cn->vtpci_v1_host_features = host_features;
	vtpci_v1_describe_features(cn, "host", host_features);

	/*
	 * Limit negotiated features to what the driver, virtqueue, and
	 * host all support.
	 */
	features = host_features & child_features;
	features = virtio_v1_filter_transport_features(features);

	cn->vtpci_v1_features = features;
	vtpci_v1_describe_features(cn, "negotiated", features);

	return (features);
}

bool
vtpci_v1_with_feature(struct vtpci_v1_common *cn, uint64_t feature)
{
	return ((cn->vtpci_v1_features & feature) != 0);
}

int
vtpci_v1_read_ivar(struct vtpci_v1_common *cn, int index, uintptr_t *result)
{
	device_t dev;
	int error;

	dev = cn->vtpci_v1_dev;
	error = 0;

	switch (index) {
	case VIRTIO_IVAR_SUBDEVICE:
		*result = pci_get_subdevice(dev);
		break;
	case VIRTIO_IVAR_VENDOR:
		*result = pci_get_vendor(dev);
		break;
	case VIRTIO_IVAR_DEVICE:
		*result = pci_get_device(dev);
		break;
	case VIRTIO_IVAR_SUBVENDOR:
		*result = pci_get_subvendor(dev);
		break;
	case VIRTIO_IVAR_MODERN:
		*result = vtpci_v1_is_modern(cn);
		break;
	default:
		error = ENOENT;
	}

	return (error);
}

int
vtpci_v1_write_ivar(struct vtpci_v1_common *cn, int index, uintptr_t value)
{
	int error;

	error = 0;

	switch (index) {
	case VIRTIO_IVAR_FEATURE_DESC:
		cn->vtpci_v1_child_feat_desc = (void *) value;
		break;
	default:
		error = ENOENT;
	}

	return (error);
}

int
vtpci_v1_alloc_virtqueues(struct vtpci_v1_common *cn, int nvqs,
    struct vq_alloc_info *vq_info)
{
	device_t dev;
	int idx, align, error;

	dev = cn->vtpci_v1_dev;

	/*
	 * This is VIRTIO_PCI_VRING_ALIGN from legacy VirtIO. In modern VirtIO,
	 * the tables do not have to be allocated contiguously, but we do so
	 * anyways.
	 */
	align = 4096;

	if (cn->vtpci_v1_nvqs != 0)
		return (EALREADY);
	if (nvqs <= 0)
		return (EINVAL);

	cn->vtpci_v1_vqs = kmalloc(nvqs * sizeof(struct vtpci_v1_virtqueue),
	    M_DEVBUF, M_NOWAIT | M_ZERO);
	if (cn->vtpci_v1_vqs == NULL)
		return (ENOMEM);

	for (idx = 0; idx < nvqs; idx++) {
		struct vtpci_v1_virtqueue *vqx;
		struct vq_alloc_info *info;
		struct virtqueue *vq;
		bus_size_t notify_offset;
		uint16_t size;

		vqx = &cn->vtpci_v1_vqs[idx];
		info = &vq_info[idx];

		size = vtpci_v1_get_vq_size(cn, idx);
		notify_offset = vtpci_v1_get_vq_notify_off(cn, idx);

		error = virtio_v1_virtqueue_alloc(dev, idx, size, notify_offset, align,
		    ~(vm_paddr_t)0, info, &vq);
		if (error) {
			device_printf(dev,
			    "cannot allocate virtqueue %d: %d\n", idx, error);
			break;
		}

		vtpci_v1_set_vq(cn, vq);

		vqx->vtv_vq = *info->vqai_vq = vq;
		vqx->vtv_no_intr = info->vqai_intr == NULL;

		cn->vtpci_v1_nvqs++;
	}

	if (error)
		vtpci_v1_free_virtqueues(cn);

	return (error);
}

static void
vtpci_v1_free_virtqueues(struct vtpci_v1_common *cn)
{
	struct vtpci_v1_virtqueue *vqx;
	int idx;

	if (cn->vtpci_v1_vqs == NULL) {
		cn->vtpci_v1_nvqs = 0;
		return;
	}

	for (idx = 0; idx < cn->vtpci_v1_nvqs; idx++) {
		vtpci_v1_disable_vq(cn, idx);

		vqx = &cn->vtpci_v1_vqs[idx];
		virtio_v1_virtqueue_free(vqx->vtv_vq);
		vqx->vtv_vq = NULL;
	}

	kfree(cn->vtpci_v1_vqs, M_DEVBUF);
	cn->vtpci_v1_vqs = NULL;
	cn->vtpci_v1_nvqs = 0;
}

void
vtpci_v1_release_child_resources(struct vtpci_v1_common *cn)
{

	vtpci_v1_free_virtqueues(cn);
}

int
vtpci_v1_setup_interrupts(struct vtpci_v1_common *cn __unused, int type __unused)
{
	return (ENXIO);
}

static int
vtpci_v1_reinit_virtqueue(struct vtpci_v1_common *cn, int idx)
{
	struct vtpci_v1_virtqueue *vqx;
	struct virtqueue *vq;
	int error;

	vqx = &cn->vtpci_v1_vqs[idx];
	vq = vqx->vtv_vq;

	KASSERT(vq != NULL, ("%s: vq %d not allocated", __func__, idx));

	error = virtio_v1_virtqueue_reinit(vq, vtpci_v1_get_vq_size(cn, idx));
	if (error == 0)
		vtpci_v1_set_vq(cn, vq);

	return (error);
}

static int
vtpci_v1_feature_sysctl(struct sysctl_req *req, struct vtpci_v1_common *cn,
    uint64_t features)
{
	struct sbuf *sb;
	int error;

	sb = sbuf_new_for_sysctl(NULL, NULL, 256, req);
	if (sb == NULL)
		return (ENOMEM);

	error = virtio_v1_describe_sbuf(sb, features, cn->vtpci_v1_child_feat_desc);
	sbuf_delete(sb);

	return (error);
}

static int
vtpci_v1_host_features_sysctl(SYSCTL_HANDLER_ARGS)
{
	struct vtpci_v1_common *cn;

	cn = arg1;

	return (vtpci_v1_feature_sysctl(req, cn, cn->vtpci_v1_host_features));
}

static int
vtpci_v1_negotiated_features_sysctl(SYSCTL_HANDLER_ARGS)
{
	struct vtpci_v1_common *cn;

	cn = arg1;

	return (vtpci_v1_feature_sysctl(req, cn, cn->vtpci_v1_features));
}

static void
vtpci_v1_setup_sysctl(struct vtpci_v1_common *cn)
{
	device_t dev;
	struct sysctl_ctx_list *ctx;
	struct sysctl_oid *tree;
	struct sysctl_oid_list *child;

	dev = cn->vtpci_v1_dev;
	ctx = device_get_sysctl_ctx(dev);
	tree = device_get_sysctl_tree(dev);
	child = SYSCTL_CHILDREN(tree);

	SYSCTL_ADD_INT(ctx, child, OID_AUTO, "nvqs",
	    CTLFLAG_RD, &cn->vtpci_v1_nvqs, 0, "Number of virtqueues");

	SYSCTL_ADD_PROC(ctx, child, OID_AUTO, "host_features",
	    CTLTYPE_STRING | CTLFLAG_RD, cn, 0,
	    vtpci_v1_host_features_sysctl, "A", "Features supported by the host");
	SYSCTL_ADD_PROC(ctx, child, OID_AUTO, "negotiated_features",
	    CTLTYPE_STRING | CTLFLAG_RD, cn, 0,
	    vtpci_v1_negotiated_features_sysctl, "A", "Features negotiated");
}
