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
#include <sys/endian.h>
#include <sys/kernel.h>
#include <sys/kthread.h>
#include <sys/limits.h>
#include <sys/malloc.h>
#include <sys/mbuf.h>
#include <sys/module.h>
#include <sys/mutex2.h>
#include <sys/queue.h>
#include <sys/sglist.h>
#include <sys/vsock.h>

#include <machine/atomic.h>

#include <dev/virtual/virtio/virtio/virtio_v1.h>
#include <dev/virtual/virtio/virtio/virtqueue_v1.h>

#include "virtio_v1_if.h"

#define	VTVSOCK_VQ_RX		0
#define	VTVSOCK_VQ_TX		1
#define	VTVSOCK_VQ_EVENT	2
#define	VTVSOCK_NVQS		3

#define	VTVSOCK_RX_BUF_LEN	8192
#define	VTVSOCK_RX_SLOTS_MAX	64
#define	VTVSOCK_EVENT_SLOTS	4

#define	VTVSOCK_RX_MAX_SEGS	8
#define	VTVSOCK_TX_MAX_SEGS	64

#define	VIRTIO_VSOCK_EVENT_TRANSPORT_RESET	0

struct virtio_vsock_config {
	uint64_t	guest_cid;
} __packed;
CTASSERT(sizeof(struct virtio_vsock_config) == 8);

struct virtio_vsock_hdr {
	uint64_t	src_cid;
	uint64_t	dst_cid;
	uint32_t	src_port;
	uint32_t	dst_port;
	uint32_t	len;
	uint16_t	type;
	uint16_t	op;
	uint32_t	flags;
	uint32_t	buf_alloc;
	uint32_t	fwd_cnt;
} __packed;
CTASSERT(sizeof(struct virtio_vsock_hdr) == 44);

struct virtio_vsock_event {
	uint32_t	id;
} __packed;
CTASSERT(sizeof(struct virtio_vsock_event) == 4);

static MALLOC_DEFINE(M_VTVSOCK, "vtvsock", "VirtIO VSOCK driver");

struct vtvsock_rx_slot {
	struct virtio_vsock_hdr		hdr;
	void				*buf;
	uint32_t			used_len;
	STAILQ_ENTRY(vtvsock_rx_slot)	link;
};

struct vtvsock_ev_slot {
	struct virtio_vsock_event	ev;
	uint32_t			used_len;
	STAILQ_ENTRY(vtvsock_ev_slot)	link;
};

struct vtvsock_tx_slot {
	struct virtio_vsock_hdr		hdr;
	struct vsock_pkt		*pkt;
	void				*linear_buf;
	STAILQ_ENTRY(vtvsock_tx_slot)	link;
};

struct vtvsock_softc {
	device_t		dev;
	uint32_t		guest_cid;
	int			tx_max_segs;
	int			detached;

	struct virtqueue	*rx_vq;
	struct virtqueue	*tx_vq;
	struct virtqueue	*ev_vq;

	struct sglist		*rx_sg;	/* protected by rx_mtx (rx & ev) */
	struct sglist		*tx_sg;	/* owned by tx_thread under tx_mtx */

	struct mtx		rx_mtx;
	struct mtx		tx_mtx;

	STAILQ_HEAD(, vtvsock_rx_slot)	rx_done_q;
	STAILQ_HEAD(, vtvsock_ev_slot)	ev_done_q;
	STAILQ_HEAD(, vsock_pkt)	tx_pending_q;

	struct thread		*rx_td;
	struct thread		*tx_td;
	bool			rx_dying;
	bool			rx_exited;
	bool			tx_dying;
	bool			tx_exited;

	struct vsock_transport	tr;
	bool			tr_registered;
};

static struct virtio_feature_desc vtvsock_feature_desc[] = {
	{ VIRTIO_F_VERSION_1,		"Version1" },
	{ VIRTIO_RING_F_INDIRECT_DESC,	"RingIndirectDesc" },
	{ VIRTIO_RING_F_EVENT_IDX,	"RingEventIdx" },
	{ 0, NULL }
};

static int	vtvsock_probe(device_t);
static int	vtvsock_attach(device_t);
static int	vtvsock_attach_completed(device_t);
static int	vtvsock_detach(device_t);

static void	vtvsock_rx_intr(void *);
static void	vtvsock_tx_intr(void *);
static void	vtvsock_event_intr(void *);

static void	vtvsock_rx_thread(void *);
static void	vtvsock_tx_thread(void *);

static uint32_t	vtvsock_get_local_cid(void *);
static int	vtvsock_send_pkt(void *, struct vsock_pkt *);

static device_method_t vtvsock_methods[] = {
	DEVMETHOD(device_probe,			vtvsock_probe),
	DEVMETHOD(device_attach,		vtvsock_attach),
	DEVMETHOD(virtio_v1_attach_completed,	vtvsock_attach_completed),
	DEVMETHOD(device_detach,		vtvsock_detach),
	DEVMETHOD_END
};

static driver_t vtvsock_driver = {
	"vtvsock",
	vtvsock_methods,
	sizeof(struct vtvsock_softc)
};

static devclass_t vtvsock_devclass;

DRIVER_MODULE(virtio_vsock, virtio_pci_modern, vtvsock_driver,
    vtvsock_devclass, NULL, NULL);
DRIVER_MODULE(virtio_vsock, virtio_mmio_modern, vtvsock_driver,
    vtvsock_devclass, NULL, NULL);
MODULE_VERSION(virtio_vsock, 1);
MODULE_DEPEND(virtio_vsock, virtio, 1, 1, 1);
MODULE_DEPEND(virtio_vsock, vsock, 1, 1, 1);

static void
vtvsock_rx_slot_free(struct vtvsock_rx_slot *slot)
{
	if (slot == NULL)
		return;
	if (slot->buf != NULL)
		kfree(slot->buf, M_VTVSOCK);
	kfree(slot, M_VTVSOCK);
}

static void
vtvsock_tx_slot_free(struct vtvsock_tx_slot *slot)
{
	if (slot == NULL)
		return;
	if (slot->pkt != NULL)
		vsock_pkt_free(slot->pkt);
	if (slot->linear_buf != NULL)
		kfree(slot->linear_buf, M_VTVSOCK);
	kfree(slot, M_VTVSOCK);
}

static void
vtvsock_hdr_to_pkt(const struct virtio_vsock_hdr *hdr, uint32_t payload_len,
    struct vsock_pkt *pkt)
{
	pkt->src_cid = le64toh(hdr->src_cid);
	pkt->dst_cid = le64toh(hdr->dst_cid);
	pkt->src_port = le32toh(hdr->src_port);
	pkt->dst_port = le32toh(hdr->dst_port);
	pkt->len = payload_len;
	pkt->type = le16toh(hdr->type);
	pkt->op = le16toh(hdr->op);
	pkt->flags = le32toh(hdr->flags);
	pkt->buf_alloc = le32toh(hdr->buf_alloc);
	pkt->fwd_cnt = le32toh(hdr->fwd_cnt);
}

static void
vtvsock_pkt_to_hdr(const struct vsock_pkt *pkt, struct virtio_vsock_hdr *hdr)
{
	hdr->src_cid = htole64(pkt->src_cid);
	hdr->dst_cid = htole64(pkt->dst_cid);
	hdr->src_port = htole32(pkt->src_port);
	hdr->dst_port = htole32(pkt->dst_port);
	hdr->len = htole32(pkt->len);
	hdr->type = htole16(pkt->type);
	hdr->op = htole16(pkt->op);
	hdr->flags = htole32(pkt->flags);
	hdr->buf_alloc = htole32(pkt->buf_alloc);
	hdr->fwd_cnt = htole32(pkt->fwd_cnt);
}

/* Caller holds rx_mtx. */
static int
vtvsock_rx_slot_enqueue(struct vtvsock_softc *sc, struct vtvsock_rx_slot *slot)
{
	int error;

	sglist_reset(sc->rx_sg);
	error = sglist_append(sc->rx_sg, &slot->hdr, sizeof(slot->hdr));
	if (error == 0)
		error = sglist_append(sc->rx_sg, slot->buf, VTVSOCK_RX_BUF_LEN);
	if (error != 0)
		return (error);

	return (virtio_v1_virtqueue_enqueue(sc->rx_vq, slot, sc->rx_sg,
	    0, sc->rx_sg->sg_nseg));
}

/* Caller holds rx_mtx. */
static int
vtvsock_ev_slot_enqueue(struct vtvsock_softc *sc, struct vtvsock_ev_slot *slot)
{
	int error;

	sglist_reset(sc->rx_sg);
	error = sglist_append(sc->rx_sg, &slot->ev, sizeof(slot->ev));
	if (error != 0)
		return (error);

	return (virtio_v1_virtqueue_enqueue(sc->ev_vq, slot, sc->rx_sg,
	    0, sc->rx_sg->sg_nseg));
}

static int
vtvsock_read_guest_cid(device_t dev, uint32_t *cidp)
{
	uint64_t raw_cid = 0, cid;

	virtio_v1_read_device_config(dev,
	    offsetof(struct virtio_vsock_config, guest_cid),
	    &raw_cid, sizeof(raw_cid));
	cid = le64toh(raw_cid);
	if (cid <= VMADDR_CID_HOST || cid > UINT32_MAX)
		return (EINVAL);

	*cidp = (uint32_t)cid;
	return (0);
}

static int
vtvsock_probe(device_t dev)
{
	if (virtio_v1_get_device_type(dev) != VIRTIO_ID_VSOCK)
		return (ENXIO);

	device_set_desc(dev, "VirtIO VSOCK Adapter");
	return (BUS_PROBE_DEFAULT);
}

static int
vtvsock_alloc_virtqueues(struct vtvsock_softc *sc)
{
	struct vq_alloc_info info[VTVSOCK_NVQS];
	const char *name = device_get_nameunit(sc->dev);

	VQ_ALLOC_INFO_INIT(&info[VTVSOCK_VQ_RX], VTVSOCK_RX_MAX_SEGS,
	    vtvsock_rx_intr, sc, &sc->rx_vq, "%s-rx", name);
	VQ_ALLOC_INFO_INIT(&info[VTVSOCK_VQ_TX], VTVSOCK_TX_MAX_SEGS,
	    vtvsock_tx_intr, sc, &sc->tx_vq, "%s-tx", name);
	VQ_ALLOC_INFO_INIT(&info[VTVSOCK_VQ_EVENT], 2,
	    vtvsock_event_intr, sc, &sc->ev_vq, "%s-event", name);

	return (virtio_v1_alloc_virtqueues(sc->dev, VTVSOCK_NVQS, info));
}

static int
vtvsock_populate_rx(struct vtvsock_softc *sc)
{
	int i, nslots, enqueued = 0, error;

	nslots = imin(virtio_v1_virtqueue_size(sc->rx_vq), VTVSOCK_RX_SLOTS_MAX);
	for (i = 0; i < nslots; i++) {
		struct vtvsock_rx_slot *slot;

		slot = kmalloc(sizeof(*slot), M_VTVSOCK, M_WAITOK | M_ZERO);
		slot->buf = kmalloc(VTVSOCK_RX_BUF_LEN, M_VTVSOCK, M_WAITOK);

		mtx_lock(&sc->rx_mtx);
		error = vtvsock_rx_slot_enqueue(sc, slot);
		mtx_unlock(&sc->rx_mtx);
		if (error != 0) {
			vtvsock_rx_slot_free(slot);
			if ((error == ENOSPC || error == EMSGSIZE) && enqueued > 0)
				break;
			return (error);
		}
		enqueued++;
	}

	return (enqueued > 0 ? 0 : ENOSPC);
}

static int
vtvsock_populate_events(struct vtvsock_softc *sc)
{
	int i, nslots, enqueued = 0, error;

	nslots = imin(virtio_v1_virtqueue_size(sc->ev_vq), VTVSOCK_EVENT_SLOTS);
	for (i = 0; i < nslots; i++) {
		struct vtvsock_ev_slot *slot;

		slot = kmalloc(sizeof(*slot), M_VTVSOCK, M_WAITOK | M_ZERO);

		mtx_lock(&sc->rx_mtx);
		error = vtvsock_ev_slot_enqueue(sc, slot);
		mtx_unlock(&sc->rx_mtx);
		if (error != 0) {
			kfree(slot, M_VTVSOCK);
			if ((error == ENOSPC || error == EMSGSIZE) && enqueued > 0)
				break;
			return (error);
		}
		enqueued++;
	}

	return (enqueued > 0 ? 0 : ENOSPC);
}

/* Called only after hardware is stopped and worker threads have exited. */
static void
vtvsock_drain_all(struct vtvsock_softc *sc)
{
	struct vtvsock_rx_slot *rx_slot;
	struct vtvsock_ev_slot *ev_slot;
	struct vtvsock_tx_slot *tx_slot;
	struct vsock_pkt *pkt;
	int last;

	if (sc->rx_vq != NULL) {
		last = 0;
		while ((rx_slot = virtio_v1_virtqueue_drain(sc->rx_vq, &last)) != NULL)
			vtvsock_rx_slot_free(rx_slot);
	}
	if (sc->ev_vq != NULL) {
		last = 0;
		while ((ev_slot = virtio_v1_virtqueue_drain(sc->ev_vq, &last)) != NULL)
			kfree(ev_slot, M_VTVSOCK);
	}
	if (sc->tx_vq != NULL) {
		last = 0;
		while ((tx_slot = virtio_v1_virtqueue_drain(sc->tx_vq, &last)) != NULL)
			vtvsock_tx_slot_free(tx_slot);
	}

	while ((rx_slot = STAILQ_FIRST(&sc->rx_done_q)) != NULL) {
		STAILQ_REMOVE_HEAD(&sc->rx_done_q, link);
		vtvsock_rx_slot_free(rx_slot);
	}
	while ((ev_slot = STAILQ_FIRST(&sc->ev_done_q)) != NULL) {
		STAILQ_REMOVE_HEAD(&sc->ev_done_q, link);
		kfree(ev_slot, M_VTVSOCK);
	}
	while ((pkt = STAILQ_FIRST(&sc->tx_pending_q)) != NULL) {
		STAILQ_REMOVE_HEAD(&sc->tx_pending_q, link);
		vsock_pkt_free(pkt);
	}
}

static void
vtvsock_stop_threads(struct vtvsock_softc *sc)
{
	if (sc->rx_td != NULL) {
		mtx_lock(&sc->rx_mtx);
		sc->rx_dying = true;
		wakeup(&sc->rx_done_q);
		while (!sc->rx_exited)
			mtxsleep(&sc->rx_exited, &sc->rx_mtx, 0, "vtvrxd", hz);
		mtx_unlock(&sc->rx_mtx);
		sc->rx_td = NULL;
	}

	if (sc->tx_td != NULL) {
		mtx_lock(&sc->tx_mtx);
		sc->tx_dying = true;
		wakeup(&sc->tx_pending_q);
		wakeup(&sc->tx_vq);
		while (!sc->tx_exited)
			mtxsleep(&sc->tx_exited, &sc->tx_mtx, 0, "vtvtxd", hz);
		mtx_unlock(&sc->tx_mtx);
		sc->tx_td = NULL;
	}
}

static void
vtvsock_stop_hw(struct vtvsock_softc *sc)
{
	atomic_store_rel_int(&sc->detached, 1);

	mtx_lock(&sc->rx_mtx);
	if (sc->rx_vq != NULL)
		virtio_v1_virtqueue_disable_intr(sc->rx_vq);
	if (sc->ev_vq != NULL)
		virtio_v1_virtqueue_disable_intr(sc->ev_vq);
	mtx_unlock(&sc->rx_mtx);

	mtx_lock(&sc->tx_mtx);
	if (sc->tx_vq != NULL)
		virtio_v1_virtqueue_disable_intr(sc->tx_vq);
	mtx_unlock(&sc->tx_mtx);

	if (device_is_attached(sc->dev))
		virtio_v1_stop(sc->dev);
}

static int
vtvsock_attach(device_t dev)
{
	struct vtvsock_softc *sc = device_get_softc(dev);
	uint64_t want_features;
	uint32_t cid;
	int error, tx_qsz;

	sc->dev = dev;
	mtx_init(&sc->rx_mtx, "vtvrx");
	mtx_init(&sc->tx_mtx, "vtvtx");
	STAILQ_INIT(&sc->rx_done_q);
	STAILQ_INIT(&sc->ev_done_q);
	STAILQ_INIT(&sc->tx_pending_q);

	virtio_v1_set_feature_desc(dev, vtvsock_feature_desc);

	want_features = VIRTIO_F_VERSION_1 | VIRTIO_RING_F_INDIRECT_DESC |
	    VIRTIO_RING_F_EVENT_IDX;
	virtio_v1_negotiate_features(dev, want_features);
	error = virtio_v1_finalize_features(dev);
	if (error != 0) {
		device_printf(dev, "cannot finalize features: %d\n", error);
		goto fail_mtx;
	}
	if (!virtio_v1_with_feature(dev, VIRTIO_F_VERSION_1)) {
		device_printf(dev, "missing VIRTIO_F_VERSION_1\n");
		error = ENXIO;
		goto fail_mtx;
	}

	error = vtvsock_read_guest_cid(dev, &cid);
	if (error != 0) {
		device_printf(dev, "invalid guest CID in device config\n");
		goto fail_mtx;
	}
	atomic_store_rel_32(&sc->guest_cid, cid);

	error = vtvsock_alloc_virtqueues(sc);
	if (error != 0) {
		device_printf(dev, "cannot allocate virtqueues: %d\n", error);
		goto fail_mtx;
	}

	tx_qsz = virtio_v1_virtqueue_size(sc->tx_vq);
	if (virtio_v1_with_feature(dev, VIRTIO_RING_F_INDIRECT_DESC))
		sc->tx_max_segs = VTVSOCK_TX_MAX_SEGS;
	else
		sc->tx_max_segs = imin(VTVSOCK_TX_MAX_SEGS, imax(2, tx_qsz));

	sc->rx_sg = sglist_alloc(VTVSOCK_RX_MAX_SEGS, M_WAITOK);
	sc->tx_sg = sglist_alloc(sc->tx_max_segs, M_WAITOK);

	error = vtvsock_populate_rx(sc);
	if (error != 0) {
		device_printf(dev, "cannot populate rx queue: %d\n", error);
		goto fail_dev;
	}
	error = vtvsock_populate_events(sc);
	if (error != 0) {
		device_printf(dev, "cannot populate event queue: %d\n", error);
		goto fail_dev;
	}

	error = kthread_create(vtvsock_rx_thread, sc, &sc->rx_td,
	    "%s_rx", device_get_nameunit(dev));
	if (error != 0) {
		sc->rx_td = NULL;
		device_printf(dev, "cannot start rx thread: %d\n", error);
		goto fail_dev;
	}
	error = kthread_create(vtvsock_tx_thread, sc, &sc->tx_td,
	    "%s_tx", device_get_nameunit(dev));
	if (error != 0) {
		sc->tx_td = NULL;
		device_printf(dev, "cannot start tx thread: %d\n", error);
		goto fail_threads;
	}

	error = virtio_v1_setup_intr(dev, INTR_MPSAFE);
	if (error != 0) {
		device_printf(dev, "cannot setup interrupts: %d\n", error);
		goto fail_threads;
	}

	virtio_v1_virtqueue_enable_intr(sc->rx_vq);
	virtio_v1_virtqueue_enable_intr(sc->tx_vq);
	virtio_v1_virtqueue_enable_intr(sc->ev_vq);

	sc->tr.get_local_cid = vtvsock_get_local_cid;
	sc->tr.send_pkt = vtvsock_send_pkt;
	sc->tr.priv = sc;

	return (0);

fail_threads:
	vtvsock_stop_hw(sc);
	vtvsock_stop_threads(sc);
fail_dev:
	virtio_v1_stop(dev);
	vtvsock_drain_all(sc);
	if (sc->rx_sg != NULL) {
		sglist_free(sc->rx_sg);
		sc->rx_sg = NULL;
	}
	if (sc->tx_sg != NULL) {
		sglist_free(sc->tx_sg);
		sc->tx_sg = NULL;
	}
fail_mtx:
	mtx_uninit(&sc->tx_mtx);
	mtx_uninit(&sc->rx_mtx);
	return (error);
}

static int
vtvsock_attach_completed(device_t dev)
{
	struct vtvsock_softc *sc = device_get_softc(dev);
	int error;

	error = vsock_transport_register(&sc->tr);
	if (error != 0) {
		device_printf(dev, "vsock_transport_register failed: %d\n",
		    error);
		return (error);
	}
	sc->tr_registered = true;

	mtx_lock(&sc->rx_mtx);
	virtio_v1_virtqueue_notify(sc->rx_vq);
	virtio_v1_virtqueue_notify(sc->ev_vq);
	mtx_unlock(&sc->rx_mtx);

	device_printf(dev, "VirtIO VSOCK attached (guest CID %u)\n",
	    atomic_load_acq_32(&sc->guest_cid));
	return (0);
}

static int
vtvsock_detach(device_t dev)
{
	struct vtvsock_softc *sc = device_get_softc(dev);
	int error;

	if (sc->tr_registered) {
		error = vsock_transport_unregister(&sc->tr);
		if (error != 0)
			return (error);
		sc->tr_registered = false;
	}

	vtvsock_stop_hw(sc);
	vtvsock_stop_threads(sc);
	vtvsock_drain_all(sc);

	if (sc->rx_sg != NULL) {
		sglist_free(sc->rx_sg);
		sc->rx_sg = NULL;
	}
	if (sc->tx_sg != NULL) {
		sglist_free(sc->tx_sg);
		sc->tx_sg = NULL;
	}
	return (0);
}

static void
vtvsock_rx_intr(void *arg)
{
	struct vtvsock_softc *sc = arg;
	struct vtvsock_rx_slot *slot;
	uint32_t len;
	int woke;

	if (atomic_load_acq_int(&sc->detached))
		return;

again:
	woke = 0;
	mtx_lock(&sc->rx_mtx);
	if (atomic_load_acq_int(&sc->detached)) {
		mtx_unlock(&sc->rx_mtx);
		return;
	}
	while ((slot = virtio_v1_virtqueue_dequeue(sc->rx_vq, &len)) != NULL) {
		slot->used_len = len;
		STAILQ_INSERT_TAIL(&sc->rx_done_q, slot, link);
		woke = 1;
	}
	if (woke)
		wakeup(&sc->rx_done_q);
	if (!sc->rx_dying &&
	    virtio_v1_virtqueue_enable_intr(sc->rx_vq) != 0) {
		virtio_v1_virtqueue_disable_intr(sc->rx_vq);
		mtx_unlock(&sc->rx_mtx);
		goto again;
	}
	mtx_unlock(&sc->rx_mtx);
}

static void
vtvsock_event_intr(void *arg)
{
	struct vtvsock_softc *sc = arg;
	struct vtvsock_ev_slot *slot;
	uint32_t len;
	int woke;

	if (atomic_load_acq_int(&sc->detached))
		return;

again:
	woke = 0;
	mtx_lock(&sc->rx_mtx);
	if (atomic_load_acq_int(&sc->detached)) {
		mtx_unlock(&sc->rx_mtx);
		return;
	}
	while ((slot = virtio_v1_virtqueue_dequeue(sc->ev_vq, &len)) != NULL) {
		slot->used_len = len;
		STAILQ_INSERT_TAIL(&sc->ev_done_q, slot, link);
		woke = 1;
	}
	if (woke)
		wakeup(&sc->rx_done_q);
	if (!sc->rx_dying &&
	    virtio_v1_virtqueue_enable_intr(sc->ev_vq) != 0) {
		virtio_v1_virtqueue_disable_intr(sc->ev_vq);
		mtx_unlock(&sc->rx_mtx);
		goto again;
	}
	mtx_unlock(&sc->rx_mtx);
}

static void
vtvsock_tx_intr(void *arg)
{
	struct vtvsock_softc *sc = arg;
	struct vtvsock_tx_slot *slot;
	STAILQ_HEAD(, vtvsock_tx_slot) done_q;
	uint32_t len;
	int woke;

	if (atomic_load_acq_int(&sc->detached))
		return;

	STAILQ_INIT(&done_q);

again:
	woke = 0;
	mtx_lock(&sc->tx_mtx);
	if (atomic_load_acq_int(&sc->detached)) {
		mtx_unlock(&sc->tx_mtx);
		goto free_done;
	}
	while ((slot = virtio_v1_virtqueue_dequeue(sc->tx_vq, &len)) != NULL) {
		STAILQ_INSERT_TAIL(&done_q, slot, link);
		woke = 1;
	}
	if (woke)
		wakeup(&sc->tx_vq);
	if (!sc->tx_dying &&
	    virtio_v1_virtqueue_enable_intr(sc->tx_vq) != 0) {
		virtio_v1_virtqueue_disable_intr(sc->tx_vq);
		mtx_unlock(&sc->tx_mtx);
		goto again;
	}
	mtx_unlock(&sc->tx_mtx);

free_done:
	while ((slot = STAILQ_FIRST(&done_q)) != NULL) {
		STAILQ_REMOVE_HEAD(&done_q, link);
		vtvsock_tx_slot_free(slot);
	}
}

static void
vtvsock_handle_rx_slot(struct vtvsock_softc *sc, struct vtvsock_rx_slot *slot)
{
	struct vsock_pkt *pkt = NULL;
	uint32_t payload_len;
	int error;

	if (slot->used_len >= sizeof(struct virtio_vsock_hdr)) {
		payload_len = le32toh(slot->hdr.len);
		if (payload_len <= slot->used_len - sizeof(struct virtio_vsock_hdr) &&
		    payload_len <= VTVSOCK_RX_BUF_LEN) {
			pkt = vsock_pkt_alloc(M_WAITOK);
			vtvsock_hdr_to_pkt(&slot->hdr, payload_len, pkt);
			if (payload_len > 0) {
				pkt->data = m_getlj((int)payload_len,
				    M_WAITOK, MT_DATA, 0, NULL);
				error = m_copyback2(pkt->data, 0,
				    (int)payload_len, slot->buf, M_WAITOK);
				if (error != 0) {
					vsock_pkt_free(pkt);
					pkt = NULL;
				}
			}
		} else {
			device_printf(sc->dev,
			    "dropping malformed rx packet (used=%u hdr.len=%u)\n",
			    slot->used_len, payload_len);
		}
	}

	mtx_lock(&sc->rx_mtx);
	if (!sc->rx_dying && !atomic_load_acq_int(&sc->detached)) {
		if (vtvsock_rx_slot_enqueue(sc, slot) == 0) {
			virtio_v1_virtqueue_notify(sc->rx_vq);
			slot = NULL;
		}
	}
	mtx_unlock(&sc->rx_mtx);

	if (slot != NULL)
		vtvsock_rx_slot_free(slot);

	if (pkt != NULL) {
		vsock_core_rx(pkt);
		vsock_pkt_free(pkt);
	}
}

static void
vtvsock_rx_thread(void *arg)
{
	struct vtvsock_softc *sc = arg;
	struct vtvsock_rx_slot *rx_slot;
	struct vtvsock_ev_slot *ev_slot;
	uint32_t ev_id, cid;
	bool valid_ev;

	mtx_lock(&sc->rx_mtx);
	for (;;) {
		if (sc->rx_dying)
			break;

		ev_slot = STAILQ_FIRST(&sc->ev_done_q);
		if (ev_slot != NULL) {
			STAILQ_REMOVE_HEAD(&sc->ev_done_q, link);
			valid_ev = (ev_slot->used_len >= sizeof(ev_slot->ev));
			ev_id = valid_ev ? le32toh(ev_slot->ev.id) : UINT32_MAX;
			if (!sc->rx_dying && !atomic_load_acq_int(&sc->detached) &&
			    vtvsock_ev_slot_enqueue(sc, ev_slot) == 0) {
				virtio_v1_virtqueue_notify(sc->ev_vq);
				ev_slot = NULL;
			}
			mtx_unlock(&sc->rx_mtx);
			if (ev_slot != NULL)
				kfree(ev_slot, M_VTVSOCK);

			if (valid_ev &&
			    ev_id == VIRTIO_VSOCK_EVENT_TRANSPORT_RESET) {
				if (vtvsock_read_guest_cid(sc->dev, &cid) == 0)
					atomic_store_rel_32(&sc->guest_cid, cid);
				vsock_core_transport_reset();
			}

			mtx_lock(&sc->rx_mtx);
			continue;
		}

		rx_slot = STAILQ_FIRST(&sc->rx_done_q);
		if (rx_slot != NULL) {
			STAILQ_REMOVE_HEAD(&sc->rx_done_q, link);
			mtx_unlock(&sc->rx_mtx);

			vtvsock_handle_rx_slot(sc, rx_slot);

			mtx_lock(&sc->rx_mtx);
			continue;
		}

		mtxsleep(&sc->rx_done_q, &sc->rx_mtx, 0, "vtvrx", 0);
	}

	sc->rx_exited = true;
	wakeup(&sc->rx_exited);
	mtx_unlock(&sc->rx_mtx);
	kthread_exit();
}

/* Build sc->tx_sg for slot (called only by tx_thread, unlocked for M_WAITOK). */
static int
vtvsock_tx_build_sg(struct vtvsock_softc *sc, struct vtvsock_tx_slot *slot)
{
	struct vsock_pkt *pkt = slot->pkt;
	int error;

	sglist_reset(sc->tx_sg);
	error = sglist_append(sc->tx_sg, &slot->hdr, sizeof(slot->hdr));
	if (error != 0 || pkt->len == 0)
		return (error);

	error = sglist_append_mbuf(sc->tx_sg, pkt->data);
	if (error == 0)
		return (0);

	/* Mbuf chain exceeded tx_max_segs: linearize into a contiguous buffer. */
	slot->linear_buf = kmalloc(pkt->len, M_VTVSOCK, M_WAITOK);
	m_copydata(pkt->data, 0, pkt->len, slot->linear_buf);

	sglist_reset(sc->tx_sg);
	error = sglist_append(sc->tx_sg, &slot->hdr, sizeof(slot->hdr));
	if (error == 0)
		error = sglist_append(sc->tx_sg, slot->linear_buf, pkt->len);
	return (error);
}

static void
vtvsock_tx_thread(void *arg)
{
	struct vtvsock_softc *sc = arg;
	struct vtvsock_tx_slot *slot;
	struct vsock_pkt *pkt;
	int error;

	mtx_lock(&sc->tx_mtx);
	for (;;) {
		if (sc->tx_dying)
			break;

		pkt = STAILQ_FIRST(&sc->tx_pending_q);
		if (pkt == NULL) {
			mtxsleep(&sc->tx_pending_q, &sc->tx_mtx, 0, "vtvtx", 0);
			continue;
		}
		STAILQ_REMOVE_HEAD(&sc->tx_pending_q, link);
		mtx_unlock(&sc->tx_mtx);

		if (pkt->len > 0 && pkt->data == NULL) {
			vsock_pkt_free(pkt);
			mtx_lock(&sc->tx_mtx);
			continue;
		}

		slot = kmalloc(sizeof(*slot), M_VTVSOCK, M_WAITOK | M_ZERO);
		slot->pkt = pkt;
		vtvsock_pkt_to_hdr(pkt, &slot->hdr);

		error = vtvsock_tx_build_sg(sc, slot);
		if (error != 0) {
			vtvsock_tx_slot_free(slot);
			mtx_lock(&sc->tx_mtx);
			continue;
		}

		mtx_lock(&sc->tx_mtx);
		for (;;) {
			if (sc->tx_dying || atomic_load_acq_int(&sc->detached)) {
				error = ENODEV;
				break;
			}
			error = virtio_v1_virtqueue_enqueue(sc->tx_vq, slot,
			    sc->tx_sg, sc->tx_sg->sg_nseg, 0);
			if (error == 0) {
				virtio_v1_virtqueue_notify(sc->tx_vq);
				break;
			}
			if ((error == ENOSPC || error == EMSGSIZE) &&
			    !virtio_v1_virtqueue_empty(sc->tx_vq)) {
				mtxsleep(&sc->tx_vq, &sc->tx_mtx, 0,
				    "vtvtxq", hz);
				continue;
			}
			break;
		}

		if (error != 0) {
			mtx_unlock(&sc->tx_mtx);
			vtvsock_tx_slot_free(slot);
			mtx_lock(&sc->tx_mtx);
		}
	}

	sc->tx_exited = true;
	wakeup(&sc->tx_exited);
	mtx_unlock(&sc->tx_mtx);
	kthread_exit();
}

static uint32_t
vtvsock_get_local_cid(void *priv)
{
	struct vtvsock_softc *sc = priv;

	return (atomic_load_acq_32(&sc->guest_cid));
}

static int
vtvsock_send_pkt(void *priv, struct vsock_pkt *pkt)
{
	struct vtvsock_softc *sc = priv;

	if (pkt == NULL)
		return (EINVAL);

	mtx_lock(&sc->tx_mtx);
	if (sc->tx_dying || atomic_load_acq_int(&sc->detached)) {
		mtx_unlock(&sc->tx_mtx);
		vsock_pkt_free(pkt);
		return (ENODEV);
	}
	STAILQ_INSERT_TAIL(&sc->tx_pending_q, pkt, link);
	wakeup(&sc->tx_pending_q);
	mtx_unlock(&sc->tx_mtx);
	return (0);
}
