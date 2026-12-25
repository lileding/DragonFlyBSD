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
#include <sys/taskqueue.h>
#include <sys/limits.h>
#include <sys/malloc.h>
#include <sys/mbuf.h>
#include <sys/module.h>
#include <sys/mutex2.h>
#include <sys/queue.h>
#include <sys/sglist.h>
#include <sys/vsock.h>

#include <machine/atomic.h>

#include <dev/virtual/virtio/virtio/virtio.h>
#include <dev/virtual/virtio/virtio/virtqueue.h>

#include "virtio_if.h"
#include "virtio_vsock.h"

#define	VTVSOCK_VQ_RX		0
#define	VTVSOCK_VQ_TX		1
#define	VTVSOCK_VQ_EVENT	2
#define	VTVSOCK_NVQS		3

#define	VTVSOCK_BUDGET		64
#define	VTVSOCK_RX_BUF_LEN	8192
#define	VTVSOCK_RX_SLOTS_MAX	64
#define	VTVSOCK_EVENT_SLOTS	4

#define	VTVSOCK_RX_MAX_SEGS	8
#define	VTVSOCK_TX_MAX_SEGS	64

static MALLOC_DEFINE(M_VTVSOCK, "vtvsock", "VirtIO VSOCK driver");

struct vtvsock_rx_slot {
	struct virtio_vsock_hdr		hdr;
	void				*buf;
};

struct vtvsock_tx_slot {
	struct virtio_vsock_hdr		hdr;
	struct vsock_pkt		*pkt;
	void				*linear_buf;
};

struct vtvsock_softc {
	device_t		dev;
	uint32_t		guest_cid;
	unsigned int		tx_pending;
	int			active;

	struct virtqueue	*rx_vq;
	struct virtqueue	*tx_vq;
	struct virtqueue	*ev_vq;

	/* The device task owns the rings and sglists while active. */
	struct sglist		*rx_sg;
	struct sglist		*tx_sg;
	struct vtvsock_tx_slot	*tx_retry;
	struct virtio_vsock_event events[VTVSOCK_EVENT_SLOTS];
	struct task		task;
	struct mtx		tx_mtx;	/* protects the pending FIFO */
	STAILQ_HEAD(, vsock_pkt)	tx_pending_q;

	struct vsock_transport	tr;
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

static void	vtvsock_schedule(void *);
static void	vtvsock_task(void *, int);

static uint32_t	vtvsock_get_local_cid(void *);
static int	vtvsock_send_pkt(void *, struct vsock_pkt *);

static device_method_t vtvsock_methods[] = {
	DEVMETHOD(device_probe,			vtvsock_probe),
	DEVMETHOD(device_attach,		vtvsock_attach),
	DEVMETHOD(virtio_attach_completed,	vtvsock_attach_completed),
	DEVMETHOD(device_detach,		vtvsock_detach),
	DEVMETHOD_END
};

static driver_t vtvsock_driver = {
	"vtvsock",
	vtvsock_methods,
	sizeof(struct vtvsock_softc)
};

static devclass_t vtvsock_devclass;

VIRTIO_DRIVER_MODULE(virtio_vsock, vtvsock_driver,
    vtvsock_devclass, NULL, NULL);
MODULE_VERSION(virtio_vsock, 1);
MODULE_DEPEND(virtio_vsock, virtio, 1, 1, 1);
MODULE_DEPEND(virtio_vsock, vsock, 1, 1, 1);

static void
vtvsock_rx_slot_free(struct vtvsock_rx_slot *slot)
{
	kfree(slot->buf, M_VTVSOCK);
	kfree(slot, M_VTVSOCK);
}

static void
vtvsock_tx_slot_free(struct vtvsock_tx_slot *slot)
{
	if (slot == NULL)
		return;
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

	return (virtqueue_enqueue(sc->rx_vq, slot, sc->rx_sg,
	    0, sc->rx_sg->sg_nseg));
}

static int
vtvsock_ev_slot_enqueue(struct vtvsock_softc *sc,
    struct virtio_vsock_event *slot)
{
	int error;

	sglist_reset(sc->rx_sg);
	error = sglist_append(sc->rx_sg, slot, sizeof(*slot));
	if (error != 0)
		return (error);

	return (virtqueue_enqueue(sc->ev_vq, slot, sc->rx_sg,
	    0, sc->rx_sg->sg_nseg));
}

static int
vtvsock_read_guest_cid(device_t dev, uint32_t *cidp)
{
	uint64_t raw_cid = 0, cid;

	virtio_read_device_config(dev,
	    offsetof(struct virtio_vsock_config, guest_cid),
	    &raw_cid, sizeof(raw_cid));
	cid = le64toh(raw_cid);
	if (cid <= VMADDR_CID_HOST || cid >= VMADDR_CID_ANY)
		return (EINVAL);

	*cidp = (uint32_t)cid;
	return (0);
}

static int
vtvsock_probe(device_t dev)
{
	if (!virtio_bus_is_modern(dev) ||
	    virtio_get_device_type(dev) != VIRTIO_ID_VSOCK)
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
	    vtvsock_schedule, sc, &sc->rx_vq, "%s-rx", name);
	VQ_ALLOC_INFO_INIT(&info[VTVSOCK_VQ_TX], VTVSOCK_TX_MAX_SEGS,
	    vtvsock_schedule, sc, &sc->tx_vq, "%s-tx", name);
	VQ_ALLOC_INFO_INIT(&info[VTVSOCK_VQ_EVENT], 2,
	    vtvsock_schedule, sc, &sc->ev_vq, "%s-event", name);

	return (virtio_alloc_virtqueues(sc->dev, VTVSOCK_NVQS, info));
}

static int
vtvsock_populate_rx(struct vtvsock_softc *sc)
{
	int i, nslots, error;

	nslots = imin(virtqueue_size(sc->rx_vq), VTVSOCK_RX_SLOTS_MAX);
	for (i = 0; i < nslots; i++) {
		struct vtvsock_rx_slot *slot;

		slot = kmalloc(sizeof(*slot), M_VTVSOCK, M_WAITOK | M_ZERO);
		slot->buf = kmalloc(VTVSOCK_RX_BUF_LEN, M_VTVSOCK, M_WAITOK);

		error = vtvsock_rx_slot_enqueue(sc, slot);
		if (error != 0) {
			vtvsock_rx_slot_free(slot);
			if ((error == ENOSPC || error == EMSGSIZE) && i > 0)
				break;
			return (error);
		}
	}

	return (0);
}

static int
vtvsock_populate_events(struct vtvsock_softc *sc)
{
	int i, error;

	for (i = 0; i < VTVSOCK_EVENT_SLOTS; i++) {
		error = vtvsock_ev_slot_enqueue(sc, &sc->events[i]);
		if (error) {
			if (i > 0 && (error == ENOSPC || error == EMSGSIZE))
				break;
			return (error);
		}
	}
	return (0);
}

/* Called by the device task on reset, or after draining it on detach. */
static void
vtvsock_purge_tx(struct vtvsock_softc *sc)
{
	struct vsock_pkt *pkt;

	while ((pkt = STAILQ_FIRST(&sc->tx_pending_q)) != NULL) {
		STAILQ_REMOVE_HEAD(&sc->tx_pending_q, link);
		vsock_pkt_free(pkt);
	}
	sc->tx_pending = 0;
	vtvsock_tx_slot_free(sc->tx_retry);
	sc->tx_retry = NULL;
}

static void
vtvsock_drain_all(struct vtvsock_softc *sc)
{
	struct vtvsock_rx_slot *rx_slot;
	struct vtvsock_tx_slot *tx_slot;
	int last;

	if (sc->rx_vq != NULL) {
		last = 0;
		while ((rx_slot = virtqueue_drain(sc->rx_vq, &last)) != NULL)
			vtvsock_rx_slot_free(rx_slot);
	}
	if (sc->ev_vq != NULL) {
		last = 0;
		while (virtqueue_drain(sc->ev_vq, &last) != NULL)
			;
	}
	if (sc->tx_vq != NULL) {
		last = 0;
		while ((tx_slot = virtqueue_drain(sc->tx_vq, &last)) != NULL)
			vtvsock_tx_slot_free(tx_slot);
	}

	vtvsock_purge_tx(sc);
}

static int
vtvsock_attach(device_t dev)
{
	struct vtvsock_softc *sc = device_get_softc(dev);
	uint64_t want_features;
	uint32_t cid;
	int error, tx_max_segs;

	sc->dev = dev;
	TASK_INIT(&sc->task, 0, vtvsock_task, sc);
	mtx_init(&sc->tx_mtx, "vtvtx");
	STAILQ_INIT(&sc->tx_pending_q);

	virtio_set_feature_desc(dev, vtvsock_feature_desc);

	want_features = VIRTIO_F_VERSION_1 | VIRTIO_RING_F_INDIRECT_DESC |
	    VIRTIO_RING_F_EVENT_IDX;
	virtio_negotiate_features(dev, want_features);
	error = virtio_finalize_features(dev);
	if (error != 0) {
		device_printf(dev, "cannot finalize features: %d\n", error);
		goto fail;
	}
	if (!virtio_with_feature(dev, VIRTIO_F_VERSION_1)) {
		device_printf(dev, "missing VIRTIO_F_VERSION_1\n");
		error = ENXIO;
		goto fail;
	}

	error = vtvsock_read_guest_cid(dev, &cid);
	if (error != 0) {
		device_printf(dev, "invalid guest CID in device config\n");
		goto fail;
	}
	atomic_store_rel_32(&sc->guest_cid, cid);

	error = vtvsock_alloc_virtqueues(sc);
	if (error != 0) {
		device_printf(dev, "cannot allocate virtqueues: %d\n", error);
		goto fail;
	}

	tx_max_segs = MIN(VTVSOCK_TX_MAX_SEGS,
	    virtqueue_max_segments(sc->tx_vq));
	if (tx_max_segs < 4 || virtqueue_max_segments(sc->rx_vq) < 4) {
		error = ENOTSUP;
		goto fail;
	}
	sc->rx_sg = sglist_alloc(MIN(VTVSOCK_RX_MAX_SEGS,
	    virtqueue_max_segments(sc->rx_vq)), M_WAITOK);
	sc->tx_sg = sglist_alloc(tx_max_segs, M_WAITOK);

	error = vtvsock_populate_rx(sc);
	if (error != 0) {
		device_printf(dev, "cannot populate rx queue: %d\n", error);
		goto fail;
	}
	error = vtvsock_populate_events(sc);
	if (error != 0) {
		device_printf(dev, "cannot populate event queue: %d\n", error);
		goto fail;
	}

	error = virtio_setup_intr(dev, INTR_MPSAFE);
	if (error != 0) {
		device_printf(dev, "cannot setup interrupts: %d\n", error);
		goto fail;
	}

	sc->tr.get_local_cid = vtvsock_get_local_cid;
	sc->tr.send_pkt = vtvsock_send_pkt;
	sc->tr.priv = sc;

	return (0);

fail:
	vtvsock_detach(dev);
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

	virtqueue_notify(sc->rx_vq);
	virtqueue_notify(sc->ev_vq);
	atomic_store_rel_int(&sc->active, 1);
	vtvsock_schedule(sc);

	device_printf(dev, "VirtIO VSOCK attached (guest CID %u)\n",
	    atomic_load_acq_32(&sc->guest_cid));
	return (0);
}

static int
vtvsock_detach(device_t dev)
{
	struct vtvsock_softc *sc = device_get_softc(dev);
	int error;

	if (atomic_load_acq_int(&sc->active)) {
		error = vsock_transport_unregister(&sc->tr);
		if (error != 0)
			return (error);
		atomic_store_rel_int(&sc->active, 0);
	}

	virtio_teardown_intr(dev);
	taskqueue_drain(taskqueue_thread[0], &sc->task);
	virtio_stop(dev);
	vtvsock_drain_all(sc);
	mtx_uninit(&sc->tx_mtx);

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
vtvsock_schedule(void *arg)
{
	struct vtvsock_softc *sc = arg;

	if (atomic_load_acq_int(&sc->active))
		taskqueue_enqueue(taskqueue_thread[0], &sc->task);
}

/* Discard completions queued under the previous CID before publishing it. */
static void
vtvsock_reset(struct vtvsock_softc *sc)
{
	struct vtvsock_rx_slot *slot;
	uint32_t len, cid;
	int n;

	mtx_lock(&sc->tx_mtx);
	atomic_store_rel_32(&sc->guest_cid, VMADDR_CID_ANY);
	vtvsock_purge_tx(sc);
	mtx_unlock(&sc->tx_mtx);
	vsock_core_transport_reset();

	n = virtqueue_nused(sc->rx_vq);
	while (n-- > 0 && (slot = virtqueue_dequeue(sc->rx_vq, &len)) != NULL) {
		if (vtvsock_rx_slot_enqueue(sc, slot) != 0)
			vtvsock_rx_slot_free(slot);
	}
	virtqueue_notify(sc->rx_vq);
	if (vtvsock_read_guest_cid(sc->dev, &cid) == 0)
		atomic_store_rel_32(&sc->guest_cid, cid);
}

static void
vtvsock_receive(struct vtvsock_rx_slot *slot, uint32_t used)
{
	struct vsock_pkt *pkt;
	uint32_t len;

	if (used < sizeof(slot->hdr) ||
	    used > sizeof(slot->hdr) + VTVSOCK_RX_BUF_LEN)
		return;
	len = le32toh(slot->hdr.len);
	if (len != used - sizeof(slot->hdr))
		return;

	pkt = vsock_pkt_alloc(M_WAITOK);
	vtvsock_hdr_to_pkt(&slot->hdr, len, pkt);
	if (len != 0) {
		pkt->data = m_getlj(len, M_WAITOK, MT_DATA, 0, NULL);
		if (m_copyback2(pkt->data, 0, len, slot->buf, M_WAITOK)) {
			vsock_pkt_free(pkt);
			return;
		}
	}
	vsock_core_rx(pkt, false);
	vsock_pkt_free(pkt);
}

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

	/* Linearize only when the chain exceeds the segment limit. */
	slot->linear_buf = kmalloc(pkt->len, M_VTVSOCK, M_WAITOK);
	m_copydata(pkt->data, 0, pkt->len, slot->linear_buf);

	sglist_reset(sc->tx_sg);
	error = sglist_append(sc->tx_sg, &slot->hdr, sizeof(slot->hdr));
	if (error == 0)
		error = sglist_append(sc->tx_sg, slot->linear_buf, pkt->len);
	return (error);
}

/*
 * Preserve the head packet and its sglist when the ring fills. Only a
 * completion can make room, so never sleep or spin on a full queue.
 */
static bool
vtvsock_transmit(struct vtvsock_softc *sc)
{
	struct vtvsock_tx_slot *slot;
	struct vsock_pkt *pkt;
	int error, n;
	bool unblocked = false;

	for (n = 0; n < VTVSOCK_BUDGET; n++) {
		slot = sc->tx_retry;
		if (slot == NULL) {
			mtx_lock(&sc->tx_mtx);
			pkt = STAILQ_FIRST(&sc->tx_pending_q);
			if (pkt != NULL) {
				STAILQ_REMOVE_HEAD(&sc->tx_pending_q, link);
				if (sc->tx_pending == virtqueue_size(sc->tx_vq) * 4)
					unblocked = true;
				sc->tx_pending--;
			}
			mtx_unlock(&sc->tx_mtx);
			if (pkt == NULL)
				break;
			slot = kmalloc(sizeof(*slot), M_VTVSOCK, M_WAITOK | M_ZERO);
			slot->pkt = pkt;
			vtvsock_pkt_to_hdr(pkt, &slot->hdr);
			error = vtvsock_tx_build_sg(sc, slot);
			if (error)
				goto failed;
		} else {
			sc->tx_retry = NULL;
		}
		error = virtqueue_enqueue(sc->tx_vq, slot, sc->tx_sg,
		    sc->tx_sg->sg_nseg, 0);
		if (error == 0)
			continue;
		if ((error == ENOSPC || error == EMSGSIZE) &&
		    !virtqueue_empty(sc->tx_vq)) {
			sc->tx_retry = slot;
			break;
		}
failed:
		vsock_core_tx_error(slot->pkt, error);
		vtvsock_tx_slot_free(slot);
	}
	if (n != 0)
		virtqueue_notify(sc->tx_vq);
	if (unblocked)
		vsock_core_tx_space();
	return (n == VTVSOCK_BUDGET);
}

static void
vtvsock_task(void *arg, int pending __unused)
{
	struct vtvsock_softc *sc = arg;
	struct virtio_vsock_event *ev;
	struct vtvsock_rx_slot *rx;
	struct vtvsock_tx_slot *tx;
	uint32_t len;
	int n;
	bool more;

	if (!atomic_load_acq_int(&sc->active))
		return;
	for (n = 0; n < VTVSOCK_EVENT_SLOTS; n++) {
		ev = virtqueue_dequeue(sc->ev_vq, &len);
		if (ev == NULL)
			break;
		if (len == sizeof(*ev) &&
		    le32toh(ev->id) == VIRTIO_VSOCK_EVENT_TRANSPORT_RESET)
			vtvsock_reset(sc);
		/* The same buffer just freed enough descriptors. */
		if (vtvsock_ev_slot_enqueue(sc, ev) != 0)
			device_printf(sc->dev, "cannot repost event buffer\n");
	}
	if (n != 0)
		virtqueue_notify(sc->ev_vq);
	for (n = 0; n < VTVSOCK_BUDGET; n++) {
		tx = virtqueue_dequeue(sc->tx_vq, &len);
		if (tx == NULL)
			break;
		vtvsock_tx_slot_free(tx);
	}
	for (n = 0; n < VTVSOCK_BUDGET; n++) {
		rx = virtqueue_dequeue(sc->rx_vq, &len);
		if (rx == NULL)
			break;
		vtvsock_receive(rx, len);
		if (vtvsock_rx_slot_enqueue(sc, rx) != 0)
			vtvsock_rx_slot_free(rx);
	}
	if (n != 0)
		virtqueue_notify(sc->rx_vq);
	more = vtvsock_transmit(sc);

	/* Check all rings after rearming, including work that raced the task. */
	more |= virtqueue_enable_intr(sc->ev_vq);
	more |= virtqueue_enable_intr(sc->tx_vq);
	more |= virtqueue_enable_intr(sc->rx_vq);
	if (more)
		vtvsock_schedule(sc);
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
	int error = 0;

	mtx_lock(&sc->tx_mtx);
	if (pkt->src_cid != atomic_load_acq_32(&sc->guest_cid))
		error = ENODEV;
	else if (pkt->len != 0 && pkt->data == NULL)
		error = EINVAL;
	else if (sc->tx_pending >= virtqueue_size(sc->tx_vq) * 4)
		error = ENOBUFS;
	if (error != 0) {
		mtx_unlock(&sc->tx_mtx);
		vsock_pkt_free(pkt);
		return (error);
	}
	sc->tx_pending++;
	STAILQ_INSERT_TAIL(&sc->tx_pending_q, pkt, link);
	mtx_unlock(&sc->tx_mtx);
	vtvsock_schedule(sc);
	return (0);
}
