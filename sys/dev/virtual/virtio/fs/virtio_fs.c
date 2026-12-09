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

#include <dev/virtual/virtio/virtio/virtio_v1.h>
#include <dev/virtual/virtio/virtio/virtqueue_v1.h>
#include <dev/virtual/virtio/fs/virtio_fs.h>

#include "virtio_v1_if.h"

#define VTFS_HIPRIO_VQ		0
#define VTFS_REQ_VQ		1
#define VTFS_NVQS		2

#define VTFS_ENQUEUE_RETRIES	30
#define VTFS_REPLY_RETRIES	6

static MALLOC_DEFINE(M_VTFS, "vtfs", "VirtIO File System");

struct vtfs_req {
	struct fuse_ipc		*fip;
	uint32_t		 used_len;
	bool			 done;
	bool			 detached;
	TAILQ_ENTRY(vtfs_req)	 wait_link;
};

struct vtfs_vq {
	struct vtfs_softc	*sc;
	struct virtqueue	*vq;
	struct sglist		*vq_sg;
	struct mtx		 vq_mtx;
	TAILQ_HEAD(, vtfs_req)	 vq_waiters;
};

struct vtfs_softc {
	device_t		 vtfs_dev;
	char			 vtfs_tag[VIRTIO_FS_TAG_LEN + 1];
	struct vtfs_vq		 vtfs_vqs[VTFS_NVQS];
	int			 vtfs_detached;
	bool			 vtfs_vqs_ready;
	bool			 vtfs_registered;
	bool			 vtfs_mounted;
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
	struct vq_alloc_info info[VTFS_NVQS];
	int i, error;

	for (i = 0; i < VTFS_NVQS; i++) {
		struct vtfs_vq *q = &sc->vtfs_vqs[i];

		q->sc = sc;
		q->vq_sg = sglist_alloc(VTFS_MAX_SEGS, M_WAITOK);
		mtx_init(&q->vq_mtx,
		    i == VTFS_HIPRIO_VQ ? "vtfs_hpq" : "vtfs_reqq");
		TAILQ_INIT(&q->vq_waiters);

		VQ_ALLOC_INFO_INIT(&info[i], VTFS_MAX_SEGS,
		    vtfs_vq_intr, q, &q->vq, "%s %s",
		    device_get_nameunit(sc->vtfs_dev),
		    i == VTFS_HIPRIO_VQ ? "hiprio" : "request");
	}

	error = virtio_v1_alloc_virtqueues(sc->vtfs_dev, VTFS_NVQS, info);
	if (error != 0) {
		for (i = 0; i < VTFS_NVQS; i++) {
			sglist_free(sc->vtfs_vqs[i].vq_sg);
			sc->vtfs_vqs[i].vq_sg = NULL;
			mtx_uninit(&sc->vtfs_vqs[i].vq_mtx);
		}
		return (error);
	}

	sc->vtfs_vqs_ready = true;
	return (0);
}

static void
vtfs_free_virtqueues(struct vtfs_softc *sc)
{
	int i;

	if (!sc->vtfs_vqs_ready)
		return;

	for (i = 0; i < VTFS_NVQS; i++) {
		struct vtfs_vq *q = &sc->vtfs_vqs[i];
		struct vtfs_req *req;
		int last = 0;

		mtx_lock(&q->vq_mtx);
		while (q->vq != NULL &&
		    (req = virtio_v1_virtqueue_drain(q->vq, &last)) != NULL) {
			KKASSERT(req->detached);
			fuse_ipc_put(req->fip);
			kfree(req, M_VTFS);
		}
		if (q->vq_sg != NULL) {
			sglist_free(q->vq_sg);
			q->vq_sg = NULL;
		}
		q->vq = NULL;
		mtx_unlock(&q->vq_mtx);
	}
	sc->vtfs_vqs_ready = false;
}

static int
vtfs_attach(device_t dev)
{
	struct vtfs_softc *sc;
	struct virtio_fs_config cfg;
	uint64_t want_features;
	int error, i;

	sc = device_get_softc(dev);
	sc->vtfs_dev = dev;

	virtio_v1_set_feature_desc(dev, vtfs_feature_desc);

	want_features = VIRTIO_F_VERSION_1 | VIRTIO_RING_F_INDIRECT_DESC |
	    VIRTIO_RING_F_EVENT_IDX;
	virtio_v1_negotiate_features(dev, want_features);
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
	bcopy(cfg.tag, sc->vtfs_tag, VIRTIO_FS_TAG_LEN);
	sc->vtfs_tag[VIRTIO_FS_TAG_LEN] = '\0';
	if (sc->vtfs_tag[0] == '\0' || strchr(sc->vtfs_tag, '/') != NULL) {
		device_printf(dev, "invalid filesystem tag\n");
		return (ENXIO);
	}

	error = vtfs_alloc_virtqueues(sc);
	if (error != 0) {
		device_printf(dev, "cannot allocate virtqueues: %d\n", error);
		return (error);
	}

	error = virtio_v1_setup_intr(dev, INTR_MPSAFE);
	if (error != 0) {
		device_printf(dev, "cannot setup interrupts: %d\n", error);
		virtio_v1_stop(dev);
		vtfs_free_virtqueues(sc);
		return (error);
	}

	for (i = 0; i < VTFS_NVQS; i++)
		virtio_v1_virtqueue_enable_intr(sc->vtfs_vqs[i].vq);

	return (0);
}

static int
vtfs_attach_completed(device_t dev)
{
	struct vtfs_softc *sc = device_get_softc(dev);

	mtx_lock(&vtfs_list_mtx);
	TAILQ_INSERT_TAIL(&vtfs_dev_list, sc, vtfs_link);
	sc->vtfs_registered = true;
	mtx_unlock(&vtfs_list_mtx);

	device_printf(dev, "tag \"%s\"\n", sc->vtfs_tag);
	return (0);
}

static int
vtfs_detach(device_t dev)
{
	struct vtfs_softc *sc = device_get_softc(dev);
	int i;

	mtx_lock(&vtfs_list_mtx);
	if (sc->vtfs_mounted) {
		mtx_unlock(&vtfs_list_mtx);
		return (EBUSY);
	}
	if (sc->vtfs_registered) {
		TAILQ_REMOVE(&vtfs_dev_list, sc, vtfs_link);
		sc->vtfs_registered = false;
	}
	mtx_unlock(&vtfs_list_mtx);

	atomic_store_rel_int(&sc->vtfs_detached, 1);

	if (sc->vtfs_vqs_ready) {
		for (i = 0; i < VTFS_NVQS; i++) {
			struct vtfs_vq *q = &sc->vtfs_vqs[i];

			mtx_lock(&q->vq_mtx);
			if (q->vq != NULL)
				virtio_v1_virtqueue_disable_intr(q->vq);
			mtx_unlock(&q->vq_mtx);
		}
	}

	if (device_is_attached(dev))
		virtio_v1_stop(dev);

	vtfs_free_virtqueues(sc);
	return (0);
}

static void
vtfs_vq_intr(void *xarg)
{
	struct vtfs_vq *q = xarg;
	struct vtfs_softc *sc = q->sc;
	struct vtfs_req *req;
	uint32_t len;
	int woke;

	if (atomic_load_acq_int(&sc->vtfs_detached))
		return;

again:
	woke = 0;
	mtx_lock(&q->vq_mtx);
	if (atomic_load_acq_int(&sc->vtfs_detached) || q->vq == NULL) {
		mtx_unlock(&q->vq_mtx);
		return;
	}
	while ((req = virtio_v1_virtqueue_dequeue(q->vq, &len)) != NULL) {
		woke = 1;
		req->used_len = len;
		req->done = true;
		if (req->detached) {
			fuse_ipc_put(req->fip);
			kfree(req, M_VTFS);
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
vtfs_acquire(const char *tag, struct vtfs_softc **scp)
{
	struct vtfs_softc *sc;

	mtx_lock(&vtfs_list_mtx);
	TAILQ_FOREACH(sc, &vtfs_dev_list, vtfs_link) {
		if (strcmp(sc->vtfs_tag, tag) == 0) {
			if (sc->vtfs_mounted) {
				mtx_unlock(&vtfs_list_mtx);
				return (EBUSY);
			}
			sc->vtfs_mounted = true;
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
	sc->vtfs_mounted = false;
	mtx_unlock(&vtfs_list_mtx);
}

/*
 * Build readable (request) and writable (reply) scatter-gather segments.
 * Use a separate sub-sglist for the writable portion so DragonFly's
 * _sglist_append_range() cannot coalesce physically adjacent request and
 * reply buffers across the readable/writable descriptor boundary.
 */
static int
vtfs_build_sg(struct sglist *sg, struct fuse_ipc *fip, size_t reply_maxlen,
    int *readablep, int *writablep)
{
	int error;

	sglist_reset(sg);
	error = sglist_append(sg, fip->request.buf, fip->request.len);
	if (error != 0)
		return (error);
	*readablep = sg->sg_nseg;
	*writablep = 0;

	if (reply_maxlen > 0) {
		struct sglist wsg;

		if (sg->sg_nseg >= sg->sg_maxseg)
			return (EFBIG);
		sglist_init(&wsg, sg->sg_maxseg - sg->sg_nseg,
		    &sg->sg_segs[sg->sg_nseg]);
		error = sglist_append(&wsg, fip->reply.buf, reply_maxlen);
		if (error != 0)
			return (error);
		*writablep = wsg.sg_nseg;
		sg->sg_nseg += *writablep;
	}

	return (0);
}

static int
vtfs_submit(struct vtfs_vq *q, struct fuse_ipc *fip, size_t reply_maxlen,
    uint32_t *used_lenp)
{
	struct fuse_mount *fmp = fip->fmp;
	struct vtfs_req *req;
	int error, readable, writable, retry;

	req = kmalloc(sizeof(*req), M_VTFS, M_WAITOK | M_ZERO);
	req->fip = fip;
	req->detached = (used_lenp == NULL);

	mtx_lock(&q->vq_mtx);
	error = vtfs_build_sg(q->vq_sg, fip, reply_maxlen,
	    &readable, &writable);
	if (error != 0) {
		mtx_unlock(&q->vq_mtx);
		kfree(req, M_VTFS);
		return (error);
	}

	retry = 0;
	for (;;) {
		if (fuse_test_dead(fmp)) {
			mtx_unlock(&q->vq_mtx);
			kfree(req, M_VTFS);
			return (ENOTCONN);
		}
		error = virtio_v1_virtqueue_enqueue(q->vq, req, q->vq_sg,
		    readable, writable);
		if (error == 0)
			break;
		if ((error == ENOSPC || error == EMSGSIZE) &&
		    !virtio_v1_virtqueue_empty(q->vq) &&
		    retry++ < VTFS_ENQUEUE_RETRIES) {
			mtxsleep(q, &q->vq_mtx, 0, "vtfsq", hz);
			continue;
		}
		mtx_unlock(&q->vq_mtx);
		kfree(req, M_VTFS);
		return (error == ENOSPC ? ETIMEDOUT : error);
	}

	/* Ring now owns a reference to fip until completion or drain. */
	refcount_acquire(&fip->refcnt);
	virtio_v1_virtqueue_notify(q->vq);

	if (used_lenp == NULL) {
		mtx_unlock(&q->vq_mtx);
		return (0);
	}

	TAILQ_INSERT_TAIL(&q->vq_waiters, req, wait_link);
	retry = 0;
	error = 0;
	while (!req->done) {
		if (fuse_test_dead(fmp)) {
			error = ENOTCONN;
			break;
		}
		error = mtxsleep(req, &q->vq_mtx, 0, "vtfsio", 5 * hz);
		if (req->done) {
			error = 0;
			break;
		}
		if (error == EWOULDBLOCK) {
			if (retry++ < VTFS_REPLY_RETRIES) {
				error = 0;
				continue;
			}
			error = ETIMEDOUT;
			break;
		}
	}
	TAILQ_REMOVE(&q->vq_waiters, req, wait_link);

	if (!req->done) {
		/* Hand off req and ring's fip reference to completion/drain. */
		req->detached = true;
		mtx_unlock(&q->vq_mtx);
		return (error);
	}

	*used_lenp = req->used_len;
	mtx_unlock(&q->vq_mtx);

	fuse_ipc_put(fip);
	kfree(req, M_VTFS);
	return (0);
}

static int
vtfs_transport_tx(struct fuse_mount *fmp, struct fuse_ipc *fip)
{
	struct vtfs_softc *sc = fmp->transport_priv;
	struct fuse_out_header *ohd;
	size_t reply_maxlen;
	uint32_t used_len;
	int error;

	if (sc == NULL)
		return (ENOTCONN);

	vtfs_abi_translate_req(fip);
	reply_maxlen = vtfs_abi_reply_maxlen(fip);
	fuse_buf_alloc(&fip->reply, reply_maxlen);

	error = vtfs_submit(&sc->vtfs_vqs[VTFS_REQ_VQ], fip, reply_maxlen,
	    &used_len);
	if (error != 0)
		return (error);

	if (used_len < sizeof(*ohd))
		return (EIO);

	ohd = fuse_out(fip);
	if (ohd->len < sizeof(*ohd) || ohd->len > reply_maxlen ||
	    ohd->len > used_len || ohd->unique != fip->unique)
		return (EPROTO);

	fip->reply.len = ohd->len;
	ohd->error = vtfs_abi_translate_error(ohd->error);
	return (0);
}

static int
vtfs_transport_tx_noreply(struct fuse_mount *fmp, struct fuse_ipc *fip)
{
	struct vtfs_softc *sc = fmp->transport_priv;

	if (sc == NULL)
		return (ENOTCONN);

	return (vtfs_submit(&sc->vtfs_vqs[VTFS_HIPRIO_VQ], fip, 0, NULL));
}

static void
vtfs_transport_kill(struct fuse_mount *fmp)
{
	struct vtfs_softc *sc = fmp->transport_priv;
	struct vtfs_req *req;
	int i;

	if (sc == NULL || !sc->vtfs_vqs_ready)
		return;

	for (i = 0; i < VTFS_NVQS; i++) {
		struct vtfs_vq *q = &sc->vtfs_vqs[i];

		mtx_lock(&q->vq_mtx);
		TAILQ_FOREACH(req, &q->vq_waiters, wait_link)
			wakeup(req);
		wakeup(q);
		mtx_unlock(&q->vq_mtx);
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
