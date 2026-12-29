/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2014 Tycho Nightingale <tycho.nightingale@pluribusnetworks.com>
 * All rights reserved.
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
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND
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

/* Adapted from FreeBSD sys/amd64/vmm/io/vatpic.c. */
#include <sys/errno.h>
#include <sys/malloc.h>
#include <sys/systm.h>

#include "../vmm_internal.h"
#include "vmm_interrupt.h"
#include "vmm_pic.h"

#define VMM_PIC_MASTER_COMMAND	0x20U
#define VMM_PIC_MASTER_DATA		0x21U
#define VMM_PIC_SLAVE_COMMAND	0xa0U
#define VMM_PIC_SLAVE_DATA		0xa1U
#define VMM_PIC_MASTER_ELCR		0x4d0U
#define VMM_PIC_SLAVE_ELCR		0x4d1U

#define ICW1_IC4	0x01
#define ICW1_RESET	0x10
#define ICW4_AEOI	0x02
#define ICW4_SFNM	0x10
#define OCW2_EOI	0x20
#define OCW2_SL		0x40
#define OCW2_R		0x80
#define OCW3_RIS	0x01
#define OCW3_RR		0x02
#define OCW3_P		0x04
#define OCW3_SELECT	0x08
#define OCW3_SMM	0x20
#define OCW3_ESMM	0x40

struct vmm_atpic {
	bool		icw4;
	int		icw_num;
	int		rd_cmd_reg;

	bool		aeoi;
	bool		poll;
	bool		rotate;
	bool		sfn;		/* special fully-nested mode */

	int		irq_base;
	uint8_t		request;	/* External IRQ requests */
	uint8_t		cascade;	/* Slave output on master IRQ2 */
	uint8_t		service;	/* Interrupt Service (ISR) */
	uint8_t		mask;		/* Interrupt Mask Register (IMR) */
	uint8_t		smm;		/* special mask mode */

	uint8_t		asserted;	/* Current input levels */
	uint8_t		elc;		/* Edge/level control */
	int		lowprio;	/* lowest priority irq */
};

/* machine->token serializes line changes, port access and injection. */
struct vmm_pic {
	struct vmm_atpic	atpic[2];
};

/*
 * Loop over all the pins in priority order from highest to lowest.
 */
#define	ATPIC_PIN_FOREACH(pinvar, atpic, tmpvar)			\
	for (tmpvar = 0, pinvar = (atpic->lowprio + 1) & 0x7;		\
	    tmpvar < 8;							\
	    tmpvar++, pinvar = (pinvar + 1) & 0x7)

static __inline int
vmm_pic_get_highest_isrpin(struct vmm_atpic *atpic)
{
	int bit, pin;
	int i;

	ATPIC_PIN_FOREACH(pin, atpic, i) {
		bit = (1 << pin);

		if (atpic->service & bit) {
			/*
			 * An IS bit that is masked by an IMR bit will not be
			 * cleared by a non-specific EOI in Special Mask Mode.
			 */
			if (atpic->smm && (atpic->mask & bit) != 0)
				continue;
			else
				return (pin);
		}
	}

	return (-1);
}

static __inline int
vmm_pic_get_highest_irrpin(struct vmm_atpic *atpic)
{
	int pending, serviced;
	int bit, pin, tmp;

	if (atpic->icw_num != 0)
		return (-1);
	pending = (atpic->request | atpic->cascade) & ~atpic->mask;
	serviced = atpic->service;
	if (atpic->smm)
		serviced &= ~atpic->mask;
	/* In SFNM a higher priority slave IRQ can nest on IRQ2. */
	if (atpic->sfn)
		serviced &= ~(atpic->cascade & pending);

	ATPIC_PIN_FOREACH(pin, atpic, tmp) {
		bit = 1 << pin;

		if (serviced & bit)
			break;
		if (pending & bit)
			return (pin);
	}

	return (-1);
}

/* The slave's output drives IRQ2. Drop it if a level is withdrawn. */
static void
vmm_pic_cascade(struct vmm_pic *pic)
{
	pic->atpic[0].cascade =
	    vmm_pic_get_highest_irrpin(&pic->atpic[1]) >= 0 ? 1 << 2 : 0;
}

static void
vmm_pic_icw1(struct vmm_atpic *atpic, uint8_t val)
{
	atpic->icw_num = 2;
	atpic->icw4 = (val & ICW1_IC4) != 0;
	atpic->request = atpic->asserted & atpic->elc;
	atpic->service = 0;
	atpic->mask = 0;
	atpic->lowprio = 7;
	atpic->rd_cmd_reg = 0;
	atpic->poll = false;
	atpic->smm = 0;
	atpic->aeoi = false;
	atpic->rotate = false;
	atpic->sfn = false;
}

static void
vmm_pic_ocw2(struct vmm_atpic *atpic, uint8_t val)
{
	atpic->rotate = ((val & OCW2_R) != 0);

	if ((val & OCW2_EOI) != 0) {
		int isr_bit;

		if ((val & OCW2_SL) != 0) {
			/* specific EOI */
			isr_bit = val & 0x7;
		} else {
			/* non-specific EOI */
			isr_bit = vmm_pic_get_highest_isrpin(atpic);
		}

		if (isr_bit != -1) {
			atpic->service &= ~(1 << isr_bit);

			if (atpic->rotate)
				atpic->lowprio = isr_bit;
		}
	} else if ((val & OCW2_SL) != 0 && atpic->rotate == true) {
		/* specific priority */
		atpic->lowprio = val & 0x7;
	}
}

static void
vmm_pic_ocw3(struct vmm_atpic *atpic, uint8_t val)
{
	if (val & OCW3_ESMM)
		atpic->smm = (val & OCW3_SMM) != 0;
	if (val & OCW3_RR)
		atpic->rd_cmd_reg = val & OCW3_RIS;
	atpic->poll = (val & OCW3_P) != 0;
}

static int
vmm_pic_select(struct vmm_pic *pic)
{
	int pin;

	pin = vmm_pic_get_highest_irrpin(&pic->atpic[0]);
	if (pin == 2 && pic->atpic[0].cascade) {
		int slave = vmm_pic_get_highest_irrpin(&pic->atpic[1]);

		if (slave >= 0)
			return 8 + slave;
	}
	return pin;
}

static int
vmm_pic_peek(struct vmm_pic *pic)
{
	int pin = vmm_pic_select(pic);

	if (pin < 0)
		return -1;
	return pic->atpic[pin >> 3].irq_base + (pin & 7);
}

/* The caller supplies an absolute level, not balanced assert/deassert calls. */
int
vmm_pic_set_irq_machine_locked(struct nvmm_machine *machine, uint32_t gsi,
	bool level, int *vector)
{
	struct vmm_pic *pic;
	struct vmm_atpic *atpic;
	uint8_t bit;

	if (machine == NULL || vector == NULL || gsi >= 16)
		return EINVAL;
	*vector = -1;
	pic = machine->pic;
	if (pic == NULL)
		return ENXIO;
	atpic = &pic->atpic[gsi >> 3];
	bit = 1U << (gsi & 7);
	if (level) {
		if (!(atpic->asserted & bit) || (atpic->elc & bit))
			atpic->request |= bit;
		atpic->asserted |= bit;
	} else {
		atpic->asserted &= ~bit;
		if (atpic->elc & bit)
			atpic->request &= ~bit;
	}
	if (gsi >= 8)
		vmm_pic_cascade(pic);
	*vector = vmm_pic_peek(pic);
	return 0;
}

int
vmm_pic_peek_locked(struct nvmm_machine *machine, uint8_t *vector)
{
	struct vmm_pic *pic;
	int value;

	if (machine == NULL || vector == NULL || machine->pic == NULL)
		return ENOENT;
	pic = machine->pic;
	value = vmm_pic_peek(pic);
	if (value < 0)
		return ENOENT;
	*vector = (uint8_t)value;
	return 0;
}

static void
vmm_pic_pin_accepted(struct vmm_atpic *atpic, int pin)
{
	atpic->cascade &= ~(1 << pin);
	if ((atpic->elc & (1 << pin)) == 0)
		atpic->request &= ~(1 << pin);

	if (atpic->aeoi == true) {
		if (atpic->rotate == true)
			atpic->lowprio = pin;
	} else {
		atpic->service |= (1 << pin);
	}
}

int
vmm_pic_accept_locked(struct nvmm_machine *machine, uint8_t *vector)
{
	struct vmm_pic *pic;
	int pin;

	if (machine == NULL || vector == NULL || machine->pic == NULL)
		return ENOENT;
	pic = machine->pic;
	pin = vmm_pic_select(pic);
	if (pin < 0)
		return ENOENT;
	*vector = pic->atpic[pin >> 3].irq_base + (pin & 7);
	if (pin >= 8) {
		vmm_pic_pin_accepted(&pic->atpic[1], pin & 7);
		vmm_pic_pin_accepted(&pic->atpic[0], 2);
		vmm_pic_cascade(pic);
	} else {
		vmm_pic_pin_accepted(&pic->atpic[0], pin);
	}
	return 0;
}

static uint8_t
vmm_pic_read(struct vmm_atpic *atpic, uint16_t port)
{
	int pin;

	if (atpic->poll) {
		atpic->poll = false;
		pin = vmm_pic_get_highest_irrpin(atpic);
		if (pin < 0)
			return 0;
		/* Poll acknowledges only the addressed controller. */
		vmm_pic_pin_accepted(atpic, pin);
		return 0x80 | pin;
	}
	if (port & 1)
		return atpic->mask;
	if (atpic->rd_cmd_reg == OCW3_RIS)
		return atpic->service;
	return atpic->request | atpic->cascade;
}

static void
vmm_pic_write(struct vmm_pic *pic, struct vmm_atpic *atpic,
    uint16_t port, uint8_t val)
{
	if (port & 1) {
		switch (atpic->icw_num) {
		case 2:
			atpic->irq_base = val & 0xf8;
			atpic->icw_num++;
			break;
		case 3:
			/* PC wiring is fixed; ICW4 is optional. */
			atpic->icw_num = atpic->icw4 ? 4 : 0;
			break;
		case 4:
			atpic->aeoi = (val & ICW4_AEOI) != 0;
			atpic->sfn = atpic == &pic->atpic[0] &&
			    (val & ICW4_SFNM) != 0;
			atpic->icw_num = 0;
			break;
		default:
			atpic->mask = val;
			break;
		}
	} else if (val & ICW1_RESET) {
		vmm_pic_icw1(atpic, val);
	} else if (atpic->icw_num == 0) {
		if (val & OCW3_SELECT)
			vmm_pic_ocw3(atpic, val);
		else
			vmm_pic_ocw2(atpic, val);
	}
}

static int
vmm_pic_pio_locked(struct vmm_pic *pic,
    struct nvmm_vcpu_state *state, const struct nvmm_x86_exit_io *exit,
    int *vector)
{
	struct vmm_atpic *atpic;
	uint16_t port = exit->port;
	uint8_t value;
	bool poll;

	switch (port) {
	case VMM_PIC_MASTER_COMMAND:
	case VMM_PIC_MASTER_DATA:
	case VMM_PIC_MASTER_ELCR:
		atpic = &pic->atpic[0];
		break;
	case VMM_PIC_SLAVE_COMMAND:
	case VMM_PIC_SLAVE_DATA:
	case VMM_PIC_SLAVE_ELCR:
		atpic = &pic->atpic[1];
		break;
	default:
		return ENOENT;
	}
	if (exit->str || exit->rep || exit->operand_size != 1)
		return EOPNOTSUPP;

	poll = false;
	value = state->gprs[NVMM_X64_GPR_RAX] & 0xff;
	if (port == VMM_PIC_MASTER_ELCR || port == VMM_PIC_SLAVE_ELCR) {
		if (exit->in) {
			value = atpic->elc;
		} else {
			/* IRQs 0, 1, 2, 8 and 13 are always edge triggered. */
			atpic->elc = value &
			    (port == VMM_PIC_MASTER_ELCR ? 0xf8 : 0xde);
			atpic->request = (atpic->request & ~atpic->elc) |
			    (atpic->asserted & atpic->elc);
		}
	} else if (exit->in) {
		poll = atpic->poll;
		value = vmm_pic_read(atpic, port);
	} else {
		vmm_pic_write(pic, atpic, port, value);
	}

	*vector = -1;
	if (!exit->in || poll) {
		if (atpic == &pic->atpic[1])
			vmm_pic_cascade(pic);
		*vector = vmm_pic_peek(pic);
	}
	if (exit->in)
		state->gprs[NVMM_X64_GPR_RAX] =
		    (state->gprs[NVMM_X64_GPR_RAX] & ~0xffULL) | value;
	state->gprs[NVMM_X64_GPR_RIP] = exit->npc;
	return 0;
}

int
vmm_pic_io(struct nvmm_machine *machine, struct nvmm_vcpu_state *state,
	const struct nvmm_x86_exit_io *exit)
{
	struct vmm_pic *pic;
	int error;
	int vector;

	if (machine == NULL || state == NULL || exit == NULL)
		return EINVAL;
	lwkt_gettoken(&machine->token);
	pic = machine->pic;
	if (pic == NULL) {
		lwkt_reltoken(&machine->token);
		return ENOENT;
	}
	error = vmm_pic_pio_locked(pic, state, exit, &vector);
	if (error == 0 && vector >= 0)
		error = machine->irqchip->irq_raise_legacy(machine,
		    (uint8_t)vector);
	lwkt_reltoken(&machine->token);
	return error;
}

void
vmm_pic_reset(struct vmm_pic *pic)
{
	bzero(pic, sizeof(*pic));
	pic->atpic[0].irq_base = 0x08;
	pic->atpic[1].irq_base = 0x70;
	pic->atpic[0].mask = pic->atpic[1].mask = 0xff;
	pic->atpic[0].lowprio = pic->atpic[1].lowprio = 7;
}

struct vmm_pic *
vmm_pic_alloc(void)
{
	struct vmm_pic *pic;

	pic = kmalloc(sizeof(*pic), M_NVMM, M_WAITOK | M_ZERO);
	if (pic == NULL)
		return NULL;
	vmm_pic_reset(pic);
	return pic;
}

void
vmm_pic_free(struct vmm_pic *pic)
{
	if (pic != NULL)
		kfree(pic, M_NVMM);
}

void
vmm_pic_destroy(struct nvmm_machine *machine)
{
	struct vmm_pic *pic;

	if (machine == NULL)
		return;
	lwkt_gettoken(&machine->token);
	pic = machine->pic;
	machine->pic = NULL;
	lwkt_reltoken(&machine->token);
	vmm_pic_free(pic);
}
