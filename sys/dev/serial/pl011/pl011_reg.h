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

#ifndef _SYS_DEV_SERIAL_PL011_REG_H_
#define _SYS_DEV_SERIAL_PL011_REG_H_

/*
 * ARM PrimeCell UART (PL011) registers, byte offsets, from the PL011
 * technical reference manual.
 */
#define	PL011_DR	0x000	/* Data */
#define	PL011_RSR	0x004	/* Receive status / error clear */
#define	PL011_FR	0x018	/* Flags */
#define	PL011_IBRD	0x024	/* Integer baud rate divisor */
#define	PL011_FBRD	0x028	/* Fractional baud rate divisor */
#define	PL011_LCR_H	0x02C	/* Line control */
#define	PL011_CR	0x030	/* Control */
#define	PL011_IFLS	0x034	/* Interrupt FIFO level select */
#define	PL011_IMSC	0x038	/* Interrupt mask set/clear */
#define	PL011_RIS	0x03C	/* Raw interrupt status */
#define	PL011_MIS	0x040	/* Masked interrupt status */
#define	PL011_ICR	0x044	/* Interrupt clear */

#ifdef _KERNEL
void	pl011_configure(vm_paddr_t base, int irq);
#endif

/* DR: error bits above the data byte */
#define	PL011_DR_DATA	0x0ff
#define	PL011_DR_FE	0x100	/* framing error */
#define	PL011_DR_PE	0x200	/* parity error */
#define	PL011_DR_BE	0x400	/* break */
#define	PL011_DR_OE	0x800	/* overrun */

/* FR */
#define	PL011_FR_BUSY	0x08	/* transmitting */
#define	PL011_FR_RXFE	0x10	/* receive FIFO empty */
#define	PL011_FR_TXFF	0x20	/* transmit FIFO full */
#define	PL011_FR_TXFE	0x80	/* transmit FIFO empty */

/* LCR_H */
#define	PL011_LCR_H_FEN	0x10	/* FIFOs enabled */

/* CR */
#define	PL011_CR_UARTEN	0x001
#define	PL011_CR_TXE	0x100
#define	PL011_CR_RXE	0x200

/* IMSC, RIS, MIS, ICR */
#define	PL011_INT_RX	0x010	/* receive */
#define	PL011_INT_TX	0x020	/* transmit */
#define	PL011_INT_RT	0x040	/* receive timeout */
#define	PL011_INT_ALL	0x7ff

#endif /* _SYS_DEV_SERIAL_PL011_REG_H_ */
