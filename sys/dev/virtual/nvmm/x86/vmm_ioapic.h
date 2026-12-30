/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Private x86 IOAPIC state, adapted from FreeBSD io/vioapic.c.
 */
#ifndef VMM_IOAPIC_H
#define VMM_IOAPIC_H

#include <sys/types.h>

#define VMM_IOAPIC_PINS	24

struct vmm_ioapic {
	uint32_t id;
	uint32_t ioregsel;
	volatile uint32_t pending_eoi;	/* Pins with Remote IRR set. */
	struct {
		uint64_t reg;
		bool asserted;
		uint8_t remote_vector;	/* Valid while Remote IRR is set. */
	} rtbl[VMM_IOAPIC_PINS];
	/* Return true if at least one LAPIC accepted the request. */
	bool (*deliver)(struct vmm_ioapic *, unsigned int pin, uint64_t entry);
};

/* The caller serializes all operations with the interrupt machine token. */
void vmm_ioapic_reset(struct vmm_ioapic *);
int vmm_ioapic_set_irq(struct vmm_ioapic *, uint32_t pin, bool level);
int vmm_ioapic_mmio(struct vmm_ioapic *, uint64_t gpa, bool write,
    uint32_t *value);
/* Acknowledge one observed EOI. True if the pin was redelivered. */
bool vmm_ioapic_eoi_pin(struct vmm_ioapic *, unsigned int pin);
void vmm_ioapic_eoi(struct vmm_ioapic *, uint8_t vector);

#endif /* VMM_IOAPIC_H */
