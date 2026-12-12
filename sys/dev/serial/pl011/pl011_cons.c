/*-
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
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
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE
 * COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT
 * OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*
 * The PL011 UART of QEMU's virt machine as the system console: polled
 * output and input for the kernel (cnputc/cngetc), and a tty for
 * userland, which /dev/console forwards to.  The tty writes by polling
 * the transmit FIFO and reads from the receive interrupts, which are
 * only enabled while it is open so that the kernel's polled input
 * (the mountroot prompt, the debugger) gets the characters otherwise.
 */

#include <sys/param.h>
#include <sys/kernel.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/fcntl.h>
#include <sys/tty.h>
#include <sys/ttydefaults.h>
#include <sys/devfs.h>
#include <sys/ucred.h>
#include <sys/uio.h>
#include <sys/cons.h>
#include <sys/device.h>
#include <sys/interrupt.h>
#include <sys/bus.h>
#include <machine/vmparam.h>

#include "pl011_reg.h"

static volatile uint32_t *pl011_base;
static int pl011_irq = -1;

static __inline uint32_t
pl011_rd(int reg)
{
	return (pl011_base[reg / 4]);
}

static __inline void
pl011_wr(int reg, uint32_t v)
{
	pl011_base[reg / 4] = v;
}

static void
pl011_putc_raw(int c)
{
	while (pl011_rd(PL011_FR) & PL011_FR_TXFF)
		;
	pl011_wr(PL011_DR, (uint32_t)c);
}

/*
 * tty device
 */
static d_open_t		pl011_open;
static d_close_t	pl011_close;
static d_ioctl_t	pl011_ioctl;

static void	pl011_tty_start(struct tty *tp);
static int	pl011_tty_param(struct tty *tp, struct termios *t);

static struct dev_ops pl011_ops = {
	{ "pl011", 0, D_TTY },
	.d_open =	pl011_open,
	.d_close =	pl011_close,
	.d_read =	ttyread,
	.d_write =	ttywrite,
	.d_ioctl =	pl011_ioctl,
	.d_kqfilter =	ttykqfilter,
	.d_revoke =	ttyrevoke
};

static int
pl011_open(struct dev_open_args *ap)
{
	cdev_t dev = ap->a_head.a_dev;
	struct tty *tp;
	int error;

	tp = ttymalloc(&dev->si_tty);
	lwkt_gettoken(&tp->t_token);
	if ((tp->t_state & TS_ISOPEN) == 0) {
		tp->t_oproc = pl011_tty_start;
		tp->t_param = pl011_tty_param;
		tp->t_stop = nottystop;
		tp->t_dev = dev;

		tp->t_state |= TS_CARR_ON | TS_CONNECTED;
		ttychars(tp);
		tp->t_iflag = TTYDEF_IFLAG;
		tp->t_oflag = TTYDEF_OFLAG;
		tp->t_cflag = TTYDEF_CFLAG;
		tp->t_lflag = TTYDEF_LFLAG;
		tp->t_ispeed = TTYDEF_SPEED;
		tp->t_ospeed = TTYDEF_SPEED;
		ttsetwater(tp);
	}
	error = (*linesw[tp->t_line].l_open)(dev, tp);
	if (error == 0) {
		/* input goes to the tty from now on */
		pl011_wr(PL011_ICR, PL011_INT_RX | PL011_INT_RT);
		pl011_wr(PL011_IMSC, PL011_INT_RX | PL011_INT_RT);
	}
	lwkt_reltoken(&tp->t_token);
	return (error);
}

static int
pl011_close(struct dev_close_args *ap)
{
	cdev_t dev = ap->a_head.a_dev;
	struct tty *tp = dev->si_tty;

	lwkt_gettoken(&tp->t_token);
	pl011_wr(PL011_IMSC, 0);
	(*linesw[tp->t_line].l_close)(tp, ap->a_fflag);
	ttyclose(tp);
	lwkt_reltoken(&tp->t_token);
	return (0);
}

static int
pl011_ioctl(struct dev_ioctl_args *ap)
{
	cdev_t dev = ap->a_head.a_dev;
	struct tty *tp = dev->si_tty;
	int error;

	lwkt_gettoken(&tp->t_token);
	error = (*linesw[tp->t_line].l_ioctl)(tp, ap->a_cmd, ap->a_data,
	    ap->a_fflag, ap->a_cred);
	if (error == ENOIOCTL)
		error = ttioctl(tp, ap->a_cmd, ap->a_data, ap->a_fflag);
	if (error == ENOIOCTL)
		error = ENOTTY;
	lwkt_reltoken(&tp->t_token);
	return (error);
}

/* The line is QEMU's: nothing to program */
static int
pl011_tty_param(struct tty *tp, struct termios *t)
{
	lwkt_gettoken(&tp->t_token);
	tp->t_ispeed = t->c_ispeed;
	tp->t_ospeed = t->c_ospeed;
	tp->t_cflag = t->c_cflag;
	lwkt_reltoken(&tp->t_token);
	return (0);
}

/* Write out the output queue by polling the transmit FIFO */
static void
pl011_tty_start(struct tty *tp)
{
	char buf[64];
	int i, n;

	lwkt_gettoken(&tp->t_token);
	if (tp->t_state & (TS_TIMEOUT | TS_TTSTOP)) {
		ttwwakeup(tp);
		lwkt_reltoken(&tp->t_token);
		return;
	}
	tp->t_state |= TS_BUSY;
	while ((n = clist_qtob(&tp->t_outq, buf, sizeof(buf))) > 0) {
		for (i = 0; i < n; i++)
			pl011_putc_raw(buf[i]);
	}
	tp->t_state &= ~TS_BUSY;
	lwkt_reltoken(&tp->t_token);
	ttwwakeup(tp);
}

/*
 * Receive and receive timeout interrupt (in its interrupt thread): pass
 * the FIFO's characters to the line discipline.
 */
static void
pl011_intr(void *arg, void *frame __unused)
{
	cdev_t dev = arg;
	struct tty *tp = dev->si_tty;
	uint32_t d;
	int c;

	if (tp == NULL)
		return;
	lwkt_gettoken(&tp->t_token);
	while ((pl011_rd(PL011_FR) & PL011_FR_RXFE) == 0) {
		d = pl011_rd(PL011_DR);
		if ((tp->t_state & TS_ISOPEN) == 0)
			continue;
		c = d & PL011_DR_DATA;
		if (d & PL011_DR_FE)
			c |= TTY_FE;
		if (d & PL011_DR_PE)
			c |= TTY_PE;
		(*linesw[tp->t_line].l_rint)(c, tp);
	}
	pl011_wr(PL011_ICR, PL011_INT_RX | PL011_INT_RT);
	lwkt_reltoken(&tp->t_token);
}

/*
 * Kernel console
 */
static void
pl011_cnprobe(struct consdev *cp)
{
	cp->cn_pri = CN_REMOTE;
	cp->cn_probegood = 1;
}

void
pl011_configure(vm_paddr_t base, int irq)
{
	pl011_base = (volatile uint32_t *)PHYS_TO_DMAP(base);
	pl011_irq = irq;
}

static void
pl011_cninit(struct consdev *cp)
{
	/* initarm has already mapped the console registers. */
}

/*
 * Late console setup, with interrupts available: the tty device and
 * its receive interrupt (masked in the UART until the tty is opened).
 */
static void
pl011_cninit_fini(struct consdev *cp)
{
	cdev_t dev;

	pl011_wr(PL011_IMSC, 0);
	dev = make_dev(&pl011_ops, 0, UID_ROOT, GID_WHEEL, 0600, "ttya");
	cp->cn_dev = dev;
	if (register_int(pl011_irq, pl011_intr, dev, "pl011", NULL,
	    INTR_MPSAFE, 0) == NULL)
		panic("PL011: cannot register IRQ %d", pl011_irq);
}

static void
pl011_cnputc(void *arg __unused, int c)
{
	pl011_putc_raw(c);
}

static int
pl011_cngetc(void *arg __unused)
{
	/* Wait for data in RX FIFO */
	while (pl011_rd(PL011_FR) & PL011_FR_RXFE)
		;
	return (pl011_rd(PL011_DR) & PL011_DR_DATA);
}

static int
pl011_cncheckc(void *arg __unused)
{
	if (pl011_rd(PL011_FR) & PL011_FR_RXFE)
		return (-1);	/* No character available */
	return (pl011_rd(PL011_DR) & PL011_DR_DATA);
}

CONS_DRIVER(pl011, pl011_cnprobe, pl011_cninit, pl011_cninit_fini, NULL,
    pl011_cngetc, pl011_cncheckc, pl011_cnputc, NULL, NULL);
