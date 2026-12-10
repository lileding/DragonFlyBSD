/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * VirtIO console driver for modern (V1) PCI and MMIO transports.
 *
 * Port 0 is exposed as /dev/vconN using DragonFly's dev_ops TTY interface.
 */

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/caps.h>
#include <sys/conf.h>
#include <sys/devfs.h>
#include <sys/endian.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/serialize.h>
#include <sys/sglist.h>
#include <sys/systm.h>
#include <sys/tty.h>
#include <sys/ttydefaults.h>
#include <sys/ucred.h>

#include <machine/atomic.h>

#include <dev/virtual/virtio/console/virtio_console.h>
#include <dev/virtual/virtio/virtio/virtio_v1.h>
#include <dev/virtual/virtio/virtio/virtqueue_v1.h>
#include "virtio_v1_if.h"

#define VCON_BUFSIZE		128
#define VCON_RX_BUFS		32	/* 32 * 128 = 4096B (page-aligned) */
#define VCON_TX_BUFS		32	/* 32 * 128 = 4096B (page-aligned) */
#define VCON_CTRL_RX_BUFS	8
#define VCON_CTRL_TX_BUFS	8
#define VCON_CTRL_BUFSIZE	256	/* 8 * 256 = 2048B (aligned) */

struct vcon_softc {
	device_t			 dev;
	struct lwkt_serialize		 serialize;
	struct tty			 tty;
	cdev_t				 cdev;

	struct virtqueue		*rx_vq;
	struct virtqueue		*tx_vq;
	struct virtqueue		*ctrl_rx_vq;
	struct virtqueue		*ctrl_tx_vq;

	uint8_t				*rx_bufs;
	uint8_t				*tx_bufs;
	uint8_t				*ctrl_rx_bufs;
	struct virtio_console_control	*ctrl_tx_bufs;
	uint32_t			 tx_free_mask;
	uint8_t				 ctrl_tx_free_mask;

	volatile int			 stopping;
	bool				 detaching;
	bool				 rx_active;
	bool				 multiport;
	bool				 port0_present;
	bool				 port0_is_console;
	bool				 port0_host_open;
	bool				 port0_guest_open;
};

static int	vcon_modevent(module_t, int, void *);
static int	vcon_probe(device_t);
static int	vcon_attach(device_t);
static int	vcon_attach_completed(device_t);
static int	vcon_detach(device_t);
static void	vcon_rx_intr(void *);
static void	vcon_tx_intr(void *);
static void	vcon_ctrl_intr(void *);
static void	vcon_ctrl_tx_intr(void *);
static void	vcon_tty_start(struct tty *);

static d_open_t		vcon_open;
static d_close_t	vcon_close;
static d_ioctl_t	vcon_ioctl;

static struct dev_ops vcon_ops = {
	{ "vcon", 0, D_TTY | D_MPSAFE },
	.d_open = vcon_open,
	.d_close = vcon_close,
	.d_read = ttyread,
	.d_write = ttywrite,
	.d_ioctl = vcon_ioctl,
	.d_kqfilter = ttykqfilter,
	.d_revoke = ttyrevoke
};

static struct virtio_feature_desc vcon_feature_desc[] = {
	{ VIRTIO_F_VERSION_1, "Version1" },
	{ VIRTIO_CONSOLE_F_MULTIPORT, "Multiport" },
	{ 0, NULL }
};

static device_method_t vcon_methods[] = {
	DEVMETHOD(device_probe,			vcon_probe),
	DEVMETHOD(device_attach,		vcon_attach),
	DEVMETHOD(virtio_v1_attach_completed,	vcon_attach_completed),
	DEVMETHOD(device_detach,		vcon_detach),
	DEVMETHOD_END
};

static driver_t vcon_driver = {
	"vcon", vcon_methods, sizeof(struct vcon_softc)
};
static devclass_t vcon_devclass;

VIRTIO_DRIVER_MODULE(virtio_console, vcon_driver, vcon_devclass,
    vcon_modevent, NULL);
MODULE_VERSION(virtio_console, 1);
MODULE_DEPEND(virtio_console, virtio, 1, 1, 1);

static inline void *
vcon_idx_to_cookie(int idx)
{
	return ((void *)(uintptr_t)(idx + 1));
}

static inline int
vcon_cookie_to_idx(void *cookie)
{
	return ((int)(uintptr_t)cookie - 1);
}

static int
vcon_vq_enqueue(struct virtqueue *vq, int idx, void *buf, size_t len,
    bool readable)
{
	struct sglist sg;
	struct sglist_seg seg[2];
	int error;

	sglist_init(&sg, nitems(seg), seg);
	error = sglist_append(&sg, buf, len);
	if (error != 0)
		return (error);
	return (virtio_v1_virtqueue_enqueue(vq, vcon_idx_to_cookie(idx), &sg,
	    readable ? sg.sg_nseg : 0, readable ? 0 : sg.sg_nseg));
}

static int
vcon_modevent(module_t mod __unused, int type, void *data __unused)
{
	switch (type) {
	case MOD_LOAD:
	case MOD_UNLOAD:
	case MOD_SHUTDOWN:
		return (0);
	default:
		return (EOPNOTSUPP);
	}
}

static void
vcon_ctrl_tx_reap_locked(struct vcon_softc *sc)
{
	void *cookie;
	int idx;

	if (sc->ctrl_tx_vq == NULL)
		return;
	while ((cookie = virtio_v1_virtqueue_dequeue(sc->ctrl_tx_vq, NULL)) != NULL) {
		idx = vcon_cookie_to_idx(cookie);
		KASSERT(idx >= 0 && idx < VCON_CTRL_TX_BUFS,
		    ("%s: bad ctrl_tx idx %d", __func__, idx));
		sc->ctrl_tx_free_mask |= (uint8_t)(1U << idx);
	}
}

static void
vcon_send_control_locked(struct vcon_softc *sc, uint32_t id, uint16_t event,
    uint16_t value)
{
	struct virtio_console_control *ctrl;
	int idx;

	if (!sc->multiport || sc->ctrl_tx_vq == NULL ||
	    atomic_load_acq_int(&sc->stopping) != 0)
		return;

	vcon_ctrl_tx_reap_locked(sc);
	if (sc->ctrl_tx_free_mask == 0 ||
	    virtio_v1_virtqueue_full(sc->ctrl_tx_vq)) {
		device_printf(sc->dev,
		    "control tx queue full (id=%u event=%u)\n", id, event);
		return;
	}

	idx = ffs(sc->ctrl_tx_free_mask) - 1;
	ctrl = &sc->ctrl_tx_bufs[idx];
	ctrl->id = htole32(id);
	ctrl->event = htole16(event);
	ctrl->value = htole16(value);

	if (vcon_vq_enqueue(sc->ctrl_tx_vq, idx, ctrl, sizeof(*ctrl), true) == 0) {
		sc->ctrl_tx_free_mask &= (uint8_t)~(1U << idx);
		virtio_v1_virtqueue_notify(sc->ctrl_tx_vq);
	}
}

static int
vcon_requeue_rx_locked(struct vcon_softc *sc, int idx)
{
	return (vcon_vq_enqueue(sc->rx_vq, idx,
	    sc->rx_bufs + (size_t)idx * VCON_BUFSIZE, VCON_BUFSIZE, false));
}

static int
vcon_requeue_ctrl_locked(struct vcon_softc *sc, int idx)
{
	return (vcon_vq_enqueue(sc->ctrl_rx_vq, idx,
	    sc->ctrl_rx_bufs + (size_t)idx * VCON_CTRL_BUFSIZE,
	    VCON_CTRL_BUFSIZE, false));
}

static void
vcon_tx_reap_locked(struct vcon_softc *sc)
{
	void *cookie;
	int idx;

	while ((cookie = virtio_v1_virtqueue_dequeue(sc->tx_vq, NULL)) != NULL) {
		idx = vcon_cookie_to_idx(cookie);
		KASSERT(idx >= 0 && idx < VCON_TX_BUFS,
		    ("%s: bad tx idx %d", __func__, idx));
		sc->tx_free_mask |= (1U << idx);
	}
}

static void
vcon_tx_start_locked(struct vcon_softc *sc, struct tty *tp)
{
	uint8_t *buf;
	int idx, copied, sent;

	vcon_tx_reap_locked(sc);

	sent = 0;
	if (atomic_load_acq_int(&sc->stopping) == 0 &&
	    (tp->t_state & (TS_TIMEOUT | TS_TTSTOP)) == 0) {
		while (sc->tx_free_mask != 0 &&
		    !virtio_v1_virtqueue_full(sc->tx_vq) &&
		    tp->t_outq.c_cc != 0) {
			idx = ffs(sc->tx_free_mask) - 1;
			buf = sc->tx_bufs + (size_t)idx * VCON_BUFSIZE;
			copied = clist_qtob(&tp->t_outq, (char *)buf,
			    VCON_BUFSIZE);
			if (copied == 0)
				break;
			if (vcon_vq_enqueue(sc->tx_vq, idx, buf, copied,
			    true) != 0)
				break;
			sc->tx_free_mask &= ~(1U << idx);
			sent++;
		}
		if (sent > 0)
			virtio_v1_virtqueue_notify(sc->tx_vq);
	}

	if (!virtio_v1_virtqueue_empty(sc->tx_vq) ||
	    (tp->t_outq.c_cc != 0 &&
	    (tp->t_state & (TS_TIMEOUT | TS_TTSTOP)) == 0))
		tp->t_state |= TS_BUSY;
	else
		tp->t_state &= ~TS_BUSY;
}

static void
vcon_rx_intr(void *arg)
{
	struct vcon_softc *sc = arg;
	struct tty *tp = &sc->tty;
	void *cookie;
	uint8_t *buf;
	uint32_t length, i;
	int idx, requeued;

	if (atomic_load_acq_int(&sc->stopping) != 0)
		return;

	lwkt_gettoken(&tp->t_token);
	lwkt_serialize_enter(&sc->serialize);
	if (atomic_load_acq_int(&sc->stopping) != 0 || sc->rx_vq == NULL ||
	    sc->rx_active)
		goto out;

	sc->rx_active = true;
	virtio_v1_virtqueue_disable_intr(sc->rx_vq);

	for (;;) {
		requeued = 0;
		while ((cookie = virtio_v1_virtqueue_dequeue(sc->rx_vq,
		    &length)) != NULL) {
			idx = vcon_cookie_to_idx(cookie);
			KASSERT(idx >= 0 && idx < VCON_RX_BUFS,
			    ("%s: bad rx idx %d", __func__, idx));
			buf = sc->rx_bufs + (size_t)idx * VCON_BUFSIZE;
			if (length > VCON_BUFSIZE)
				length = VCON_BUFSIZE;

			if ((tp->t_state & TS_ISOPEN) != 0 && length > 0) {
				/* l_rint() may synchronously trigger tty echo. */
				lwkt_serialize_exit(&sc->serialize);
				for (i = 0; i < length; i++)
					(*linesw[tp->t_line].l_rint)(
					    (u_char)buf[i], tp);
				lwkt_serialize_enter(&sc->serialize);
			}

			if (atomic_load_acq_int(&sc->stopping) != 0 ||
			    sc->rx_vq == NULL)
				break;

			if (vcon_requeue_rx_locked(sc, idx) != 0)
				device_printf(sc->dev,
				    "could not requeue receive buffer\n");
			else
				requeued++;
		}
		if (requeued > 0 && sc->rx_vq != NULL)
			virtio_v1_virtqueue_notify(sc->rx_vq);
		if (atomic_load_acq_int(&sc->stopping) != 0 ||
		    sc->rx_vq == NULL)
			break;
		if (virtio_v1_virtqueue_enable_intr(sc->rx_vq) != 0) {
			virtio_v1_virtqueue_disable_intr(sc->rx_vq);
			continue;
		}
		break;
	}

	sc->rx_active = false;
	wakeup(&sc->rx_active);
out:
	lwkt_serialize_exit(&sc->serialize);
	lwkt_reltoken(&tp->t_token);
}

static void
vcon_tx_intr(void *arg)
{
	struct vcon_softc *sc = arg;
	struct tty *tp = &sc->tty;
	bool need_wakeup = false;

	if (atomic_load_acq_int(&sc->stopping) != 0)
		return;

	lwkt_gettoken(&tp->t_token);
	lwkt_serialize_enter(&sc->serialize);
	if (atomic_load_acq_int(&sc->stopping) != 0 || sc->tx_vq == NULL)
		goto out;

	virtio_v1_virtqueue_disable_intr(sc->tx_vq);
	for (;;) {
		vcon_tx_start_locked(sc, tp);
		need_wakeup = true;
		if (atomic_load_acq_int(&sc->stopping) != 0)
			break;
		if (virtio_v1_virtqueue_enable_intr(sc->tx_vq) != 0) {
			virtio_v1_virtqueue_disable_intr(sc->tx_vq);
			continue;
		}
		break;
	}
out:
	lwkt_serialize_exit(&sc->serialize);
	if (need_wakeup)
		ttwwakeup(tp);
	lwkt_reltoken(&tp->t_token);
}

static void
vcon_ctrl_intr(void *arg)
{
	struct vcon_softc *sc = arg;
	struct tty *tp = &sc->tty;
	struct virtio_console_control ctrl;
	void *cookie;
	uint8_t *buf;
	uint32_t length, id;
	uint16_t event, value;
	int idx, requeued;

	if (atomic_load_acq_int(&sc->stopping) != 0)
		return;

	lwkt_gettoken(&tp->t_token);
	lwkt_serialize_enter(&sc->serialize);
	if (atomic_load_acq_int(&sc->stopping) != 0 || sc->ctrl_rx_vq == NULL)
		goto out;

	virtio_v1_virtqueue_disable_intr(sc->ctrl_rx_vq);
	for (;;) {
		requeued = 0;
		while ((cookie = virtio_v1_virtqueue_dequeue(sc->ctrl_rx_vq,
		    &length)) != NULL) {
			idx = vcon_cookie_to_idx(cookie);
			KASSERT(idx >= 0 && idx < VCON_CTRL_RX_BUFS,
			    ("%s: bad ctrl_rx idx %d", __func__, idx));
			buf = sc->ctrl_rx_bufs + (size_t)idx * VCON_CTRL_BUFSIZE;

			if (length >= sizeof(ctrl)) {
				memcpy(&ctrl, buf, sizeof(ctrl));
				id = le32toh(ctrl.id);
				event = le16toh(ctrl.event);
				value = le16toh(ctrl.value);

				switch (event) {
				case VIRTIO_CONSOLE_PORT_ADD:
					if (id == 0) {
						sc->port0_present = true;
						vcon_send_control_locked(sc, 0,
						    VIRTIO_CONSOLE_PORT_READY, 1);
						if ((tp->t_state & TS_ISOPEN) != 0 &&
						    !sc->port0_guest_open) {
							sc->port0_guest_open = true;
							vcon_send_control_locked(sc, 0,
							    VIRTIO_CONSOLE_PORT_OPEN, 1);
						}
					} else {
						vcon_send_control_locked(sc, id,
						    VIRTIO_CONSOLE_PORT_READY, 0);
					}
					break;
				case VIRTIO_CONSOLE_PORT_REMOVE:
					if (id == 0) {
						sc->port0_present = false;
						sc->port0_host_open = false;
						sc->port0_guest_open = false;
					}
					break;
				case VIRTIO_CONSOLE_CONSOLE_PORT:
					if (id == 0)
						sc->port0_is_console = (value != 0);
					break;
				case VIRTIO_CONSOLE_PORT_OPEN:
					if (id == 0)
						sc->port0_host_open = (value != 0);
					break;
				default:
					break;
				}
			}

			if (vcon_requeue_ctrl_locked(sc, idx) != 0)
				device_printf(sc->dev,
				    "could not requeue control buffer\n");
			else
				requeued++;
		}
		if (requeued > 0)
			virtio_v1_virtqueue_notify(sc->ctrl_rx_vq);
		if (atomic_load_acq_int(&sc->stopping) != 0)
			break;
		if (virtio_v1_virtqueue_enable_intr(sc->ctrl_rx_vq) != 0) {
			virtio_v1_virtqueue_disable_intr(sc->ctrl_rx_vq);
			continue;
		}
		break;
	}
out:
	lwkt_serialize_exit(&sc->serialize);
	lwkt_reltoken(&tp->t_token);
}

static void
vcon_ctrl_tx_intr(void *arg)
{
	struct vcon_softc *sc = arg;

	if (atomic_load_acq_int(&sc->stopping) != 0)
		return;

	lwkt_serialize_enter(&sc->serialize);
	if (atomic_load_acq_int(&sc->stopping) != 0 || sc->ctrl_tx_vq == NULL)
		goto out;

	virtio_v1_virtqueue_disable_intr(sc->ctrl_tx_vq);
	for (;;) {
		vcon_ctrl_tx_reap_locked(sc);
		if (atomic_load_acq_int(&sc->stopping) != 0)
			break;
		if (virtio_v1_virtqueue_enable_intr(sc->ctrl_tx_vq) != 0) {
			virtio_v1_virtqueue_disable_intr(sc->ctrl_tx_vq);
			continue;
		}
		break;
	}
out:
	lwkt_serialize_exit(&sc->serialize);
}

static void
vcon_drain_vq(struct virtqueue *vq)
{
	int last = 0;

	if (vq == NULL)
		return;
	while (virtio_v1_virtqueue_drain(vq, &last) != NULL)
		;
}

static void
vcon_stop_and_drain(struct vcon_softc *sc)
{
	atomic_swap_int(&sc->stopping, 1);

	lwkt_serialize_enter(&sc->serialize);
	if (sc->rx_vq != NULL)
		virtio_v1_virtqueue_disable_intr(sc->rx_vq);
	if (sc->tx_vq != NULL)
		virtio_v1_virtqueue_disable_intr(sc->tx_vq);
	if (sc->ctrl_rx_vq != NULL)
		virtio_v1_virtqueue_disable_intr(sc->ctrl_rx_vq);
	if (sc->ctrl_tx_vq != NULL)
		virtio_v1_virtqueue_disable_intr(sc->ctrl_tx_vq);
	lwkt_serialize_exit(&sc->serialize);

	virtio_v1_stop(sc->dev);

	lwkt_serialize_enter(&sc->serialize);
	while (sc->rx_active)
		zsleep(&sc->rx_active, &sc->serialize, 0, "vconrx", hz / 10);
	vcon_drain_vq(sc->rx_vq);
	vcon_drain_vq(sc->tx_vq);
	vcon_drain_vq(sc->ctrl_rx_vq);
	vcon_drain_vq(sc->ctrl_tx_vq);
	sc->rx_vq = NULL;
	sc->tx_vq = NULL;
	sc->ctrl_rx_vq = NULL;
	sc->ctrl_tx_vq = NULL;
	lwkt_serialize_exit(&sc->serialize);
}

static void
vcon_free_buffers(struct vcon_softc *sc)
{
	if (sc->rx_bufs != NULL) {
		kfree(sc->rx_bufs, M_DEVBUF);
		sc->rx_bufs = NULL;
	}
	if (sc->tx_bufs != NULL) {
		kfree(sc->tx_bufs, M_DEVBUF);
		sc->tx_bufs = NULL;
	}
	if (sc->ctrl_rx_bufs != NULL) {
		kfree(sc->ctrl_rx_bufs, M_DEVBUF);
		sc->ctrl_rx_bufs = NULL;
	}
	if (sc->ctrl_tx_bufs != NULL) {
		kfree(sc->ctrl_tx_bufs, M_DEVBUF);
		sc->ctrl_tx_bufs = NULL;
	}
}

static int
vcon_probe(device_t dev)
{
	if (virtio_v1_get_device_type(dev) != VIRTIO_ID_CONSOLE)
		return (ENXIO);
	device_set_desc(dev, "VirtIO Console Adapter");
	return (BUS_PROBE_DEFAULT);
}

static int
vcon_attach(device_t dev)
{
	struct vcon_softc *sc = device_get_softc(dev);
	struct vq_alloc_info info[4];
	struct tty *tp = &sc->tty;
	int error, i;

	sc->dev = dev;
	lwkt_serialize_init(&sc->serialize);
	virtio_v1_set_feature_desc(dev, vcon_feature_desc);

	sc->multiport = (virtio_v1_negotiate_features(dev,
	    VIRTIO_CONSOLE_F_MULTIPORT) & VIRTIO_CONSOLE_F_MULTIPORT) != 0;
	error = virtio_v1_finalize_features(dev);
	if (error != 0)
		return (error);

	VQ_ALLOC_INFO_INIT(&info[0], 0, vcon_rx_intr, sc, &sc->rx_vq,
	    "%s receive", device_get_nameunit(dev));
	VQ_ALLOC_INFO_INIT(&info[1], 0, vcon_tx_intr, sc, &sc->tx_vq,
	    "%s transmit", device_get_nameunit(dev));
	if (sc->multiport) {
		VQ_ALLOC_INFO_INIT(&info[2], 0, vcon_ctrl_intr, sc,
		    &sc->ctrl_rx_vq, "%s control receive",
		    device_get_nameunit(dev));
		VQ_ALLOC_INFO_INIT(&info[3], 0, vcon_ctrl_tx_intr, sc,
		    &sc->ctrl_tx_vq, "%s control transmit",
		    device_get_nameunit(dev));
	}
	error = virtio_v1_alloc_virtqueues(dev, sc->multiport ? 4 : 2, info);
	if (error != 0)
		return (error);

	sc->rx_bufs = kmalloc(VCON_RX_BUFS * VCON_BUFSIZE, M_DEVBUF,
	    M_WAITOK | M_ZERO);
	sc->tx_bufs = kmalloc(VCON_TX_BUFS * VCON_BUFSIZE, M_DEVBUF,
	    M_WAITOK | M_ZERO);
	sc->tx_free_mask = UINT32_MAX;
	if (sc->multiport) {
		sc->ctrl_rx_bufs = kmalloc(VCON_CTRL_RX_BUFS * VCON_CTRL_BUFSIZE,
		    M_DEVBUF, M_WAITOK | M_ZERO);
		sc->ctrl_tx_bufs = kmalloc(
		    VCON_CTRL_TX_BUFS * sizeof(*sc->ctrl_tx_bufs),
		    M_DEVBUF, M_WAITOK | M_ZERO);
		sc->ctrl_tx_free_mask = 0xff;
	}

	ttyinit(tp);
	ttyregister(tp);
	tp->t_oproc = vcon_tty_start;
	tp->t_param = NULL;
	tp->t_stop = nottystop;

	lwkt_serialize_enter(&sc->serialize);
	error = 0;
	for (i = 0; i < VCON_RX_BUFS &&
	    !virtio_v1_virtqueue_full(sc->rx_vq); i++) {
		error = vcon_requeue_rx_locked(sc, i);
		if (error != 0)
			break;
	}
	if (error == 0 && sc->multiport) {
		for (i = 0; i < VCON_CTRL_RX_BUFS &&
		    !virtio_v1_virtqueue_full(sc->ctrl_rx_vq); i++) {
			error = vcon_requeue_ctrl_locked(sc, i);
			if (error != 0)
				break;
		}
	}
	lwkt_serialize_exit(&sc->serialize);
	if (error != 0)
		goto fail;

	error = virtio_v1_setup_intr(dev, INTR_MPSAFE);
	if (error != 0)
		goto fail;

	lwkt_serialize_enter(&sc->serialize);
	(void)virtio_v1_virtqueue_enable_intr(sc->rx_vq);
	(void)virtio_v1_virtqueue_enable_intr(sc->tx_vq);
	if (sc->multiport) {
		(void)virtio_v1_virtqueue_enable_intr(sc->ctrl_rx_vq);
		(void)virtio_v1_virtqueue_enable_intr(sc->ctrl_tx_vq);
	}
	lwkt_serialize_exit(&sc->serialize);

	return (0);

fail:
	vcon_stop_and_drain(sc);
	lwkt_gettoken(&tp->t_token);
	ttyunregister(tp);
	tp->t_oproc = NULL;
	lwkt_reltoken(&tp->t_token);
	vcon_free_buffers(sc);
	return (error);
}

static int
vcon_attach_completed(device_t dev)
{
	struct vcon_softc *sc = device_get_softc(dev);
	struct tty *tp = &sc->tty;
	cdev_t cdev;

	lwkt_serialize_enter(&sc->serialize);
	virtio_v1_virtqueue_notify(sc->rx_vq);
	if (sc->multiport) {
		virtio_v1_virtqueue_notify(sc->ctrl_rx_vq);
		vcon_send_control_locked(sc, 0, VIRTIO_CONSOLE_DEVICE_READY, 1);
	}
	lwkt_serialize_exit(&sc->serialize);

	cdev = make_dev(&vcon_ops, device_get_unit(dev), UID_ROOT, GID_WHEEL,
	    0600, "vcon%d", device_get_unit(dev));
	if (cdev == NULL)
		return (ENOMEM);

	lwkt_gettoken(&tp->t_token);
	cdev->si_drv1 = sc;
	cdev->si_tty = tp;
	tp->t_dev = cdev;
	sc->cdev = cdev;
	lwkt_reltoken(&tp->t_token);

	return (0);
}

static int
vcon_detach(device_t dev)
{
	struct vcon_softc *sc = device_get_softc(dev);
	struct tty *tp = &sc->tty;
	cdev_t cdev;

	lwkt_gettoken(&tp->t_token);
	if ((tp->t_state & TS_ISOPEN) != 0 || tp->t_refs != 0) {
		lwkt_reltoken(&tp->t_token);
		return (EBUSY);
	}
	sc->detaching = true;
	cdev = sc->cdev;
	sc->cdev = NULL;
	if (cdev != NULL) {
		cdev->si_drv1 = NULL;
		cdev->si_tty = NULL;
	}
	tp->t_dev = NULL;
	tp->t_oproc = NULL;
	lwkt_reltoken(&tp->t_token);

	if (cdev != NULL) {
		destroy_dev(cdev);
		devfs_config();
	}

	vcon_stop_and_drain(sc);

	lwkt_gettoken(&tp->t_token);
	ttyunregister(tp);
	lwkt_reltoken(&tp->t_token);

	vcon_free_buffers(sc);
	return (0);
}

static int
vcon_open(struct dev_open_args *ap)
{
	cdev_t dev = ap->a_head.a_dev;
	struct vcon_softc *sc = dev->si_drv1;
	struct tty *tp;
	bool first_open;
	int error;

	if (sc == NULL)
		return (ENXIO);
	tp = &sc->tty;

	lwkt_gettoken(&tp->t_token);
	if (sc->detaching || dev->si_drv1 != sc) {
		lwkt_reltoken(&tp->t_token);
		return (ENXIO);
	}
	first_open = ((tp->t_state & TS_ISOPEN) == 0);
	if (first_open) {
		tp->t_state |= TS_CARR_ON;
		ttychars(tp);
		tp->t_iflag = TTYDEF_IFLAG;
		tp->t_oflag = TTYDEF_OFLAG;
		tp->t_cflag = TTYDEF_CFLAG | CLOCAL;
		tp->t_lflag = TTYDEF_LFLAG;
		tp->t_ispeed = tp->t_ospeed = TTYDEF_SPEED;
		ttsetwater(tp);
	} else if ((tp->t_state & TS_XCLUDE) != 0 &&
	    caps_priv_check(ap->a_cred, SYSCAP_RESTRICTEDROOT)) {
		lwkt_reltoken(&tp->t_token);
		return (EBUSY);
	}
	error = (*linesw[tp->t_line].l_open)(dev, tp);
	if (error == 0 && first_open) {
		lwkt_serialize_enter(&sc->serialize);
		if (sc->multiport && sc->port0_present &&
		    !sc->port0_guest_open) {
			sc->port0_guest_open = true;
			vcon_send_control_locked(sc, 0,
			    VIRTIO_CONSOLE_PORT_OPEN, 1);
		}
		lwkt_serialize_exit(&sc->serialize);
	}
	lwkt_reltoken(&tp->t_token);
	return (error);
}

static int
vcon_close(struct dev_close_args *ap)
{
	cdev_t dev = ap->a_head.a_dev;
	struct vcon_softc *sc = dev->si_drv1;
	struct tty *tp;

	if (sc == NULL)
		return (0);
	tp = &sc->tty;

	lwkt_gettoken(&tp->t_token);
	if ((tp->t_state & TS_ISOPEN) != 0) {
		(*linesw[tp->t_line].l_close)(tp, ap->a_fflag);
		ttyclose(tp);
	}
	lwkt_serialize_enter(&sc->serialize);
	if (sc->multiport && sc->port0_guest_open) {
		sc->port0_guest_open = false;
		if (sc->port0_present)
			vcon_send_control_locked(sc, 0,
			    VIRTIO_CONSOLE_PORT_OPEN, 0);
	}
	lwkt_serialize_exit(&sc->serialize);
	lwkt_reltoken(&tp->t_token);
	return (0);
}

static int
vcon_ioctl(struct dev_ioctl_args *ap)
{
	cdev_t dev = ap->a_head.a_dev;
	struct vcon_softc *sc = dev->si_drv1;
	struct tty *tp = dev->si_tty;
	int error;

	if (sc == NULL || tp == NULL)
		return (ENXIO);

	lwkt_gettoken(&tp->t_token);
	if (sc->detaching || dev->si_drv1 != sc) {
		lwkt_reltoken(&tp->t_token);
		return (ENXIO);
	}
	error = (*linesw[tp->t_line].l_ioctl)(tp, ap->a_cmd, ap->a_data,
	    ap->a_fflag, ap->a_cred);
	if (error == ENOIOCTL)
		error = ttioctl(tp, ap->a_cmd, ap->a_data, ap->a_fflag);
	lwkt_reltoken(&tp->t_token);
	return (error == ENOIOCTL ? ENOTTY : error);
}

static void
vcon_tty_start(struct tty *tp)
{
	struct vcon_softc *sc;
	bool need_wakeup = false;

	lwkt_gettoken(&tp->t_token);
	sc = (tp->t_dev == NULL) ? NULL : tp->t_dev->si_drv1;
	if (sc != NULL && atomic_load_acq_int(&sc->stopping) == 0) {
		lwkt_serialize_enter(&sc->serialize);
		if (atomic_load_acq_int(&sc->stopping) == 0 &&
		    sc->tx_vq != NULL) {
			vcon_tx_start_locked(sc, tp);
			need_wakeup = true;
		}
		lwkt_serialize_exit(&sc->serialize);
	} else {
		need_wakeup = true;
	}
	if (need_wakeup)
		ttwwakeup(tp);
	lwkt_reltoken(&tp->t_token);
}
