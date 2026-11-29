/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project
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

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/mutex2.h>
#include <sys/queue.h>
#include <sys/sglist.h>
#include <sys/endian.h>
#include <sys/limits.h>

#include <dev/virtual/virtio/virtio/virtio_v1.h>
#include <dev/virtual/virtio/virtio/virtqueue_v1.h>
#include <dev/virtual/virtio/fs/virtio_fs.h>

#include "virtio_v1_if.h"

#define VTFS_HIPRIO_VQ		0
#define VTFS_FIRST_REQ_VQ	1
#define VTFS_MAX_REQ_VQS	16

static MALLOC_DEFINE(M_VTFS, "vtfs", "VirtIO File System");

struct vtfs_vq {
	struct vtfs_softc	*sc;
	struct virtqueue	*vq;
	struct mtx		 vq_mtx;
	int			 idx;
};

struct vtfs_req {
	struct fuse_ipc		*fip;
	struct sglist		*sg;
	int			 done;
	int			 aborted;
	int			 err;
	uint32_t		 used_len;
};

struct vtfs_softc {
	device_t		 vtfs_dev;
	uint64_t		 vtfs_features;
	char			 vtfs_tag[VIRTIO_FS_TAG_LEN + 1];
	int			 vtfs_nreq_vqs;
	int			 vtfs_nvqs;
	struct vtfs_vq		*vtfs_vqs;
	struct fuse_mount	*vtfs_fmp;
	bool			 vtfs_registered;
	bool			 vtfs_mounted;
	bool			 vtfs_dying;
	TAILQ_ENTRY(vtfs_softc)	 vtfs_link;
};

static struct mtx vtfs_list_mtx;
static TAILQ_HEAD(, vtfs_softc) vtfs_dev_list =
    TAILQ_HEAD_INITIALIZER(vtfs_dev_list);

static struct virtio_feature_desc vtfs_feature_desc[] = {
	{ VIRTIO_F_VERSION_1,		"Version1" },
	{ VIRTIO_RING_F_INDIRECT_DESC,	"RingIndirectDesc" },
	{ VIRTIO_RING_F_EVENT_IDX,	"RingEventIdx" },
	{ 0, NULL }
};

static int	vtfs_probe(device_t);
static int	vtfs_attach(device_t);
static int	vtfs_attach_completed(device_t);
static int	vtfs_detach(device_t);
static void	vtfs_vq_intr(void *);

static device_method_t vtfs_methods[] = {
	DEVMETHOD(device_probe,			vtfs_probe),
	DEVMETHOD(device_attach,		vtfs_attach),
	DEVMETHOD(virtio_v1_attach_completed,	vtfs_attach_completed),
	DEVMETHOD(device_detach,		vtfs_detach),
	DEVMETHOD_END
};

static driver_t vtfs_driver = {
	"vtfs",
	vtfs_methods,
	sizeof(struct vtfs_softc)
};

static devclass_t vtfs_devclass;

DRIVER_MODULE(virtio_fs, virtio_pci_modern, vtfs_driver,
    vtfs_devclass, NULL, NULL);
DRIVER_MODULE(virtio_fs, virtio_mmio_modern, vtfs_driver,
    vtfs_devclass, NULL, NULL);
MODULE_VERSION(virtio_fs, 1);
MODULE_DEPEND(virtio_fs, virtio, 1, 1, 1);
MODULE_DEPEND(virtio_fs, virtio_pci, 1, 1, 1);
MODULE_DEPEND(virtio_fs, virtio_mmio, 1, 1, 1);
MODULE_DEPEND(virtio_fs, fuse, 1, 1, 1);

static void
vtfs_drv_init(void *dummy __unused)
{
	mtx_init(&vtfs_list_mtx, "vtfs_list");
}

static void
vtfs_drv_fini(void *dummy __unused)
{
	mtx_uninit(&vtfs_list_mtx);
}

SYSINIT(vtfs_init, SI_SUB_DRIVERS, SI_ORDER_FIRST, vtfs_drv_init, NULL);
SYSUNINIT(vtfs_fini, SI_SUB_DRIVERS, SI_ORDER_FIRST, vtfs_drv_fini, NULL);

static int
vtfs_probe(device_t dev)
{
	if (virtio_v1_get_device_type(dev) != VIRTIO_ID_FS)
		return (ENXIO);

	device_set_desc(dev, "VirtIO File System Adapter");
	return (BUS_PROBE_DEFAULT);
}

static int
vtfs_alloc_virtqueues(struct vtfs_softc *sc)
{
	struct vq_alloc_info *info;
	int i, error;

	sc->vtfs_vqs = kmalloc(sc->vtfs_nvqs * sizeof(struct vtfs_vq),
	    M_VTFS, M_WAITOK | M_ZERO);
	info = kmalloc(sc->vtfs_nvqs * sizeof(struct vq_alloc_info),
	    M_TEMP, M_WAITOK | M_ZERO);

	for (i = 0; i < sc->vtfs_nvqs; i++) {
		sc->vtfs_vqs[i].sc = sc;
		sc->vtfs_vqs[i].idx = i;
		mtx_init(&sc->vtfs_vqs[i].vq_mtx,
		    i == VTFS_HIPRIO_VQ ? "vtfs_hpq" : "vtfs_reqq");

		if (i == VTFS_HIPRIO_VQ) {
			VQ_ALLOC_INFO_INIT(&info[i], VTFS_MAX_SEGS,
			    vtfs_vq_intr, &sc->vtfs_vqs[i],
			    &sc->vtfs_vqs[i].vq, "%s hiprio",
			    device_get_nameunit(sc->vtfs_dev));
		} else {
			VQ_ALLOC_INFO_INIT(&info[i], VTFS_MAX_SEGS,
			    vtfs_vq_intr, &sc->vtfs_vqs[i],
			    &sc->vtfs_vqs[i].vq, "%s request %d",
			    device_get_nameunit(sc->vtfs_dev), i - 1);
		}
	}

	error = virtio_v1_alloc_virtqueues(sc->vtfs_dev, sc->vtfs_nvqs, info);
	kfree(info, M_TEMP);
	if (error != 0) {
		for (i = 0; i < sc->vtfs_nvqs; i++)
			mtx_uninit(&sc->vtfs_vqs[i].vq_mtx);
		kfree(sc->vtfs_vqs, M_VTFS);
		sc->vtfs_vqs = NULL;
	}
	return (error);
}

static int
vtfs_attach(device_t dev)
{
	struct vtfs_softc *sc;
	struct virtio_fs_config cfg;
	uint64_t want_features;
	uint32_t nreq;
	int error, i, len;

	sc = device_get_softc(dev);
	sc->vtfs_dev = dev;

	virtio_v1_set_feature_desc(dev, vtfs_feature_desc);

	want_features = VIRTIO_F_VERSION_1 | VIRTIO_RING_F_INDIRECT_DESC |
	    VIRTIO_RING_F_EVENT_IDX;
	sc->vtfs_features = virtio_v1_negotiate_features(dev, want_features);
	error = virtio_v1_finalize_features(dev);
	if (error != 0) {
		device_printf(dev, "cannot finalize features: %d\n", error);
		return (error);
	}
	if (!virtio_v1_with_feature(dev, VIRTIO_F_VERSION_1)) {
		device_printf(dev, "missing VIRTIO_F_VERSION_1\n");
		return (ENXIO);
	}

	bzero(&cfg, sizeof(cfg));
	virtio_v1_read_device_config_array(dev,
	    offsetof(struct virtio_fs_config, tag),
	    cfg.tag, sizeof(uint8_t), VIRTIO_FS_TAG_LEN);
	virtio_v1_read_device_config(dev,
	    offsetof(struct virtio_fs_config, num_request_queues),
	    &cfg.num_request_queues, sizeof(cfg.num_request_queues));
	bcopy(cfg.tag, sc->vtfs_tag, VIRTIO_FS_TAG_LEN);
	sc->vtfs_tag[VIRTIO_FS_TAG_LEN] = '\0';
	len = strlen(sc->vtfs_tag);
	if (len == 0 || strchr(sc->vtfs_tag, '/') != NULL) {
		device_printf(dev, "invalid filesystem tag\n");
		return (ENXIO);
	}

	nreq = le32toh(cfg.num_request_queues);
	if (nreq == 0)
		nreq = 1;
	if (nreq > VTFS_MAX_REQ_VQS)
		nreq = VTFS_MAX_REQ_VQS;

	sc->vtfs_nreq_vqs = (int)nreq;
	sc->vtfs_nvqs = 1 + sc->vtfs_nreq_vqs;

	error = vtfs_alloc_virtqueues(sc);
	if (error != 0) {
		device_printf(dev, "cannot allocate virtqueues: %d\n", error);
		return (error);
	}

	error = virtio_v1_setup_intr(dev, INTR_MPSAFE);
	if (error != 0) {
		device_printf(dev, "cannot setup interrupts: %d\n", error);
		goto fail_vqs;
	}

	for (i = 0; i < sc->vtfs_nvqs; i++)
		virtio_v1_virtqueue_enable_intr(sc->vtfs_vqs[i].vq);

	return (0);

fail_vqs:
	virtio_v1_stop(dev);
	for (i = 0; i < sc->vtfs_nvqs; i++)
		mtx_uninit(&sc->vtfs_vqs[i].vq_mtx);
	kfree(sc->vtfs_vqs, M_VTFS);
	sc->vtfs_vqs = NULL;
	return (error);
}

static int
vtfs_attach_completed(device_t dev)
{
	struct vtfs_softc *sc;

	sc = device_get_softc(dev);

	mtx_lock(&vtfs_list_mtx);
	TAILQ_INSERT_TAIL(&vtfs_dev_list, sc, vtfs_link);
	sc->vtfs_registered = true;
	mtx_unlock(&vtfs_list_mtx);

	device_printf(dev, "tag \"%s\", %d request queue(s)\n",
	    sc->vtfs_tag, sc->vtfs_nreq_vqs);

	return (0);
}

static void
vtfs_req_free(struct vtfs_req *req)
{
	if (req->sg != NULL) {
		sglist_free(req->sg);
		req->sg = NULL;
	}
	kfree(req, M_VTFS);
}

static void
vtfs_drain_vq(struct vtfs_vq *q)
{
	struct vtfs_req *req;
	int last = 0;

	mtx_lock(&q->vq_mtx);
	while ((req = virtio_v1_virtqueue_drain(q->vq, &last)) != NULL) {
		if (req->aborted) {
			fuse_ipc_put(req->fip);
			vtfs_req_free(req);
		} else {
			req->err = ENXIO;
			req->done = 1;
			wakeup(req);
		}
	}
	wakeup(q);
	mtx_unlock(&q->vq_mtx);
}

static int
vtfs_detach(device_t dev)
{
	struct vtfs_softc *sc;
	int i;

	sc = device_get_softc(dev);

	mtx_lock(&vtfs_list_mtx);
	if (sc->vtfs_mounted) {
		mtx_unlock(&vtfs_list_mtx);
		return (EBUSY);
	}
	if (sc->vtfs_registered) {
		TAILQ_REMOVE(&vtfs_dev_list, sc, vtfs_link);
		sc->vtfs_registered = false;
	}
	sc->vtfs_dying = true;
	mtx_unlock(&vtfs_list_mtx);

	if (device_is_attached(dev))
		virtio_v1_stop(dev);

	if (sc->vtfs_vqs != NULL) {
		for (i = 0; i < sc->vtfs_nvqs; i++) {
			vtfs_drain_vq(&sc->vtfs_vqs[i]);
			mtx_uninit(&sc->vtfs_vqs[i].vq_mtx);
		}
		kfree(sc->vtfs_vqs, M_VTFS);
		sc->vtfs_vqs = NULL;
	}

	return (0);
}

static void
vtfs_vq_intr(void *xarg)
{
	struct vtfs_vq *q = xarg;
	struct vtfs_req *req;
	uint32_t len;
	int woke = 0;

again:
	mtx_lock(&q->vq_mtx);
	while ((req = virtio_v1_virtqueue_dequeue(q->vq, &len)) != NULL) {
		woke = 1;
		req->used_len = len;
		req->done = 1;
		if (req->aborted) {
			fuse_ipc_put(req->fip);
			vtfs_req_free(req);
		} else {
			wakeup(req);
		}
	}
	if (woke)
		wakeup(q);
	if (virtio_v1_virtqueue_enable_intr(q->vq) != 0) {
		virtio_v1_virtqueue_disable_intr(q->vq);
		mtx_unlock(&q->vq_mtx);
		goto again;
	}
	mtx_unlock(&q->vq_mtx);
}

int
vtfs_acquire(const char *tag, struct fuse_mount *fmp, struct vtfs_softc **scp)
{
	struct vtfs_softc *sc;

	mtx_lock(&vtfs_list_mtx);
	TAILQ_FOREACH(sc, &vtfs_dev_list, vtfs_link) {
		if (strcmp(sc->vtfs_tag, tag) == 0) {
			if (sc->vtfs_dying) {
				mtx_unlock(&vtfs_list_mtx);
				return (ENXIO);
			}
			if (sc->vtfs_mounted) {
				mtx_unlock(&vtfs_list_mtx);
				return (EBUSY);
			}
			sc->vtfs_mounted = true;
			sc->vtfs_fmp = fmp;
			*scp = sc;
			mtx_unlock(&vtfs_list_mtx);
			return (0);
		}
	}
	mtx_unlock(&vtfs_list_mtx);
	return (ENOENT);
}

void
vtfs_release(struct vtfs_softc *sc)
{
	if (sc == NULL)
		return;

	mtx_lock(&vtfs_list_mtx);
	sc->vtfs_fmp = NULL;
	sc->vtfs_mounted = false;
	mtx_unlock(&vtfs_list_mtx);
}

uint32_t
vtfs_max_io_size(struct vtfs_softc *sc __unused)
{
	return (VTFS_MAX_IO_SIZE);
}

static void
vtfs_translate_request_oflags(struct fuse_ipc *fip)
{
	struct fuse_in_header *ihd = fuse_in(fip);

	switch (ihd->opcode) {
	case FUSE_OPEN:
	case FUSE_OPENDIR:
		if (fuse_in_data_size(fip) >= sizeof(struct fuse_open_in)) {
			struct fuse_open_in *foi = fuse_in_data(fip);
			foi->flags = vtfs_dfly_to_linux_oflags(foi->flags);
		}
		break;
	case FUSE_CREATE:
		if (fuse_in_data_size(fip) >= sizeof(struct fuse_create_in)) {
			struct fuse_create_in *fci = fuse_in_data(fip);
			fci->flags = vtfs_dfly_to_linux_oflags(fci->flags);
		}
		break;
	default:
		break;
	}
}

static int
vtfs_submit(struct vtfs_vq *q, struct vtfs_req *req, int readable, int writable,
    bool wait_reply, bool *handed_off)
{
	struct vtfs_softc *sc = q->sc;
	struct fuse_ipc *fip = req->fip;
	struct fuse_mount *fmp = fip->fmp;
	int error, retry;

	*handed_off = false;
	mtx_lock(&q->vq_mtx);
	for (;;) {
		if (sc->vtfs_dying || fuse_test_dead(fmp)) {
			mtx_unlock(&q->vq_mtx);
			return (ENOTCONN);
		}
		error = virtio_v1_virtqueue_enqueue(q->vq, req, req->sg,
		    readable, writable);
		if (error == 0)
			break;
		if ((error == ENOSPC || error == EMSGSIZE) &&
		    !virtio_v1_virtqueue_empty(q->vq)) {
			mtxsleep(q, &q->vq_mtx, 0, "vtfsq", hz);
			continue;
		}
		mtx_unlock(&q->vq_mtx);
		return (error);
	}

	virtio_v1_virtqueue_notify(q->vq);

	if (!wait_reply) {
		*handed_off = true;
		mtx_unlock(&q->vq_mtx);
		return (0);
	}

	retry = 0;
	while (!req->done) {
		if (sc->vtfs_dying || fuse_test_dead(fmp)) {
			req->aborted = 1;
			*handed_off = true;
			mtx_unlock(&q->vq_mtx);
			return (ENOTCONN);
		}
		error = mtxsleep(req, &q->vq_mtx, 0, "vtfsio", 5 * hz);
		if (req->done)
			break;
		if (error == EWOULDBLOCK) {
			if (retry++ < 6)
				continue;
			req->aborted = 1;
			*handed_off = true;
			mtx_unlock(&q->vq_mtx);
			return (ETIMEDOUT);
		}
	}

	mtx_unlock(&q->vq_mtx);
	return (0);
}

static int
vtfs_transport_tx(struct fuse_mount *fmp, struct fuse_ipc *fip)
{
	struct vtfs_softc *sc = fmp->transport_priv;
	struct vtfs_vq *q;
	struct vtfs_req *req;
	struct fuse_in_header *ihd;
	struct fuse_out_header *ohd;
	size_t reply_maxlen;
	int error, readable, writable;
	bool handed_off;

	if (sc == NULL || sc->vtfs_dying)
		return (ENOTCONN);

	ihd = fuse_in(fip);
	vtfs_translate_request_oflags(fip);
	reply_maxlen = vtfs_reply_maxlen(ihd);
	if (reply_maxlen < sizeof(struct fuse_out_header))
		reply_maxlen = sizeof(struct fuse_out_header);

	fuse_buf_alloc(&fip->reply, reply_maxlen);

	req = kmalloc(sizeof(*req), M_VTFS, M_WAITOK | M_ZERO);
	req->sg = sglist_alloc(VTFS_MAX_SEGS, M_WAITOK);
	req->fip = fip;

	sglist_reset(req->sg);
	error = sglist_append(req->sg, fip->request.buf, fip->request.len);
	if (error != 0)
		goto fail;
	readable = req->sg->sg_nseg;

	error = sglist_append(req->sg, fip->reply.buf, reply_maxlen);
	if (error != 0)
		goto fail;
	writable = req->sg->sg_nseg - readable;

	/* Retain a reference while the descriptor chain is owned by the ring. */
	refcount_acquire(&fip->refcnt);
	q = &sc->vtfs_vqs[VTFS_FIRST_REQ_VQ];
	error = vtfs_submit(q, req, readable, writable, true, &handed_off);
	if (error != 0) {
		if (!handed_off) {
			fuse_ipc_put(fip);
			vtfs_req_free(req);
		}
		return (error);
	}

	error = req->err;
	if (error == 0) {
		if (req->used_len < sizeof(*ohd)) {
			error = EIO;
		} else {
			ohd = fuse_out(fip);
			if (ohd->len < sizeof(*ohd) ||
			    ohd->len > reply_maxlen ||
			    ohd->len > req->used_len) {
				error = EPROTO;
			} else {
				fip->reply.len = ohd->len;
				if (ohd->error < 0) {
					uint32_t uerr = -(uint32_t)ohd->error;
					ohd->error = -vtfs_linux_to_dfly_errno(
					    uerr > INT_MAX ? INT_MAX : (int)uerr);
				} else if (ohd->error > 0) {
					ohd->error = vtfs_linux_to_dfly_errno(ohd->error);
				}
			}
		}
	}

	fuse_ipc_put(fip);
	vtfs_req_free(req);
	return (error);

fail:
	vtfs_req_free(req);
	return (error);
}

static int
vtfs_transport_tx_noreply(struct fuse_mount *fmp, struct fuse_ipc *fip)
{
	struct vtfs_softc *sc = fmp->transport_priv;
	struct vtfs_vq *q;
	struct vtfs_req *req;
	int error, readable;
	bool handed_off;

	if (sc == NULL || sc->vtfs_dying) {
		fuse_ipc_put(fip);
		return (ENOTCONN);
	}

	req = kmalloc(sizeof(*req), M_VTFS, M_WAITOK | M_ZERO);
	req->sg = sglist_alloc(VTFS_MAX_SEGS, M_WAITOK);
	req->fip = fip;
	req->aborted = 1;

	sglist_reset(req->sg);
	error = sglist_append(req->sg, fip->request.buf, fip->request.len);
	if (error != 0) {
		vtfs_req_free(req);
		fuse_ipc_put(fip);
		return (error);
	}
	readable = req->sg->sg_nseg;

	q = &sc->vtfs_vqs[VTFS_HIPRIO_VQ];
	error = vtfs_submit(q, req, readable, 0, false, &handed_off);
	if (error != 0) {
		if (!handed_off) {
			vtfs_req_free(req);
			fuse_ipc_put(fip);
		}
		return (error);
	}

	return (0);
}

static void
vtfs_transport_kill(struct fuse_mount *fmp)
{
	struct vtfs_softc *sc = fmp->transport_priv;
	int i;

	if (sc == NULL || sc->vtfs_vqs == NULL)
		return;

	for (i = 0; i < sc->vtfs_nvqs; i++) {
		mtx_lock(&sc->vtfs_vqs[i].vq_mtx);
		wakeup(&sc->vtfs_vqs[i]);
		mtx_unlock(&sc->vtfs_vqs[i].vq_mtx);
	}
}

static void
vtfs_transport_destroy(struct fuse_mount *fmp)
{
	struct vtfs_softc *sc = fmp->transport_priv;

	fmp->transport_priv = NULL;
	vtfs_release(sc);
}

const struct fuse_transport_ops vtfs_transport_ops = {
	.tx = vtfs_transport_tx,
	.tx_noreply = vtfs_transport_tx_noreply,
	.kill = vtfs_transport_kill,
	.destroy = vtfs_transport_destroy,
};
