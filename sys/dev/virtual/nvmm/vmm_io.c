/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * VMM core I/O trap registrations -- see vmm.h.
 */
#include <sys/errno.h>
#include <sys/malloc.h>
#include <sys/mman.h>

#include "vmm_internal.h"
#include "vmm_io.h"

static int vmm_io_trap(struct nvmm_machine *, enum vmm_io_space,
    enum vmm_io_direction, uint64_t, uint64_t,
    union vmm_io_handler, void *, vmm_io_t *);
static bool vmm_io_contains(const struct vmm_io *, uint64_t,
    enum vmm_io_width);

int
vmm_machine_trap_pio_read(vmm_machine_t machine, uint16_t base,
    uint32_t size, vmm_io_read_handler_t handler, void *argument,
    vmm_io_t *io)
{
	union vmm_io_handler trap;

	trap.read = handler;
	return vmm_io_trap(machine, VMM_IO_PIO, VMM_IO_READ, base, size,
	    trap, argument, io);
}

int
vmm_machine_trap_pio_write(vmm_machine_t machine, uint16_t base,
    uint32_t size, vmm_io_write_handler_t handler, void *argument,
    vmm_io_t *io)
{
	union vmm_io_handler trap;

	trap.write = handler;
	return vmm_io_trap(machine, VMM_IO_PIO, VMM_IO_WRITE, base, size,
	    trap, argument, io);
}

int
vmm_machine_trap_mmio_read(vmm_machine_t machine, uint64_t base,
    uint64_t size, vmm_io_read_handler_t handler, void *argument,
    vmm_io_t *io)
{
	union vmm_io_handler trap;

	trap.read = handler;
	return vmm_io_trap(machine, VMM_IO_MMIO, VMM_IO_READ, base, size,
	    trap, argument, io);
}

int
vmm_machine_trap_mmio_write(vmm_machine_t machine, uint64_t base,
    uint64_t size, vmm_io_write_handler_t handler, void *argument,
    vmm_io_t *io)
{
	union vmm_io_handler trap;

	trap.write = handler;
	return vmm_io_trap(machine, VMM_IO_MMIO, VMM_IO_WRITE, base, size,
	    trap, argument, io);
}

int
vmm_machine_untrap(vmm_machine_t machine, vmm_io_t io)
{
	if (machine == NULL || io == NULL || io->machine != machine)
		return EINVAL;
	lwkt_gettoken(&machine->token);
	TAILQ_REMOVE(&machine->io_list, io, entry);
	io->machine = NULL;
	lwkt_reltoken(&machine->token);
	kfree(io, M_NVMM);
	return 0;
}

int
vmm_io_handle_pio(struct nvmm_machine *machine, struct nvmm_cpu *vcpu,
    const struct nvmm_vcpu_exit *exit)
{
	struct vmm_io_read read;
	struct vmm_io_write write;
	uint64_t mask;
	unsigned int size;
	int error;

	if (exit->u.io.str || exit->u.io.rep)
		return ENOENT;
	size = exit->u.io.operand_size;
	if (size != 1 && size != 2 && size != 4)
		return ENOENT;
	if (exit->u.io.in) {
		read.address = exit->u.io.port;
		read.width = (enum vmm_io_width)size;
		read.value = 0;
		error = vmm_io_dispatch_read(vcpu, VMM_IO_PIO, &read);
		if (error == 0) {
			mask = (1ULL << (size * NBBY)) - 1;
			/* IN EAX zero-extends; IN AL/AX preserves high bits. */
			vcpu->comm->state.gprs[NVMM_X64_GPR_RAX] =
			    (vcpu->comm->state.gprs[NVMM_X64_GPR_RAX] &
			    (size == 4 ? 0 : ~mask)) |
			    (read.value & mask);
			vcpu->comm->state.gprs[NVMM_X64_GPR_RIP] = exit->u.io.npc;
		}
		return error;
	}
	write.address = exit->u.io.port;
	write.width = (enum vmm_io_width)size;
	write.value = vcpu->comm->state.gprs[NVMM_X64_GPR_RAX];
	write.value &= (1ULL << (size * 8)) - 1;
	error = vmm_io_dispatch_write(machine, vcpu, VMM_IO_PIO, &write);
	if (error == 0)
		vcpu->comm->state.gprs[NVMM_X64_GPR_RIP] = exit->u.io.npc;
	return error;
}

static int
vmm_io_trap(struct nvmm_machine *machine, enum vmm_io_space space,
    enum vmm_io_direction direction, uint64_t base, uint64_t size,
    union vmm_io_handler handler, void *argument,
    vmm_io_t *io)
{
	struct vmm_io *entry;

	if (machine == NULL || io == NULL || size == 0 ||
	    size > UINT64_MAX - base)
		return EINVAL;
	if ((direction == VMM_IO_READ && handler.read == NULL) ||
	    (direction == VMM_IO_WRITE && handler.write == NULL))
		return EINVAL;
	if (space == VMM_IO_PIO &&
	    (base > UINT16_MAX || size > (uint64_t)UINT16_MAX + 1 - base))
		return EINVAL;
	*io = NULL;
	entry = kmalloc(sizeof(*entry), M_NVMM, M_WAITOK | M_ZERO);
	if (entry == NULL)
		return ENOMEM;
	entry->machine = machine;
	entry->handler = handler;
	entry->argument = argument;
	entry->base = base;
	entry->size = size;
	entry->space = space;
	entry->direction = direction;
	lwkt_gettoken(&machine->token);
	if (machine->irqchip != NULL &&
	    vmm_irqchip_reserved(space == VMM_IO_PIO, base, base + size)) {
		lwkt_reltoken(&machine->token);
		kfree(entry, M_NVMM);
		return EBUSY;
	}
	TAILQ_INSERT_TAIL(&machine->io_list, entry, entry);
	lwkt_reltoken(&machine->token);
	*io = entry;
	return 0;
}

int
vmm_io_dispatch_read(struct nvmm_cpu *vcpu, enum vmm_io_space space,
    struct vmm_io_read *read)
{
	struct nvmm_machine *machine = vcpu->machine;
	struct vmm_io *entry;
	int error = ENOENT;

	lwkt_gettoken(&machine->token);
	TAILQ_FOREACH(entry, &machine->io_list, entry) {
		if (entry->space != space || entry->direction != VMM_IO_READ ||
		    !vmm_io_contains(entry, read->address, read->width))
			continue;
		error = entry->handler.read(vcpu, entry->argument, read);
		if (error != ENOENT)
			break;
	}
	lwkt_reltoken(&machine->token);
	return error;
}

int
vmm_io_dispatch_write(struct nvmm_machine *machine, struct nvmm_cpu *vcpu,
    enum vmm_io_space space,
    const struct vmm_io_write *write)
{
	struct vmm_io *entry;
	int error = ENOENT;

	lwkt_gettoken(&machine->token);
	TAILQ_FOREACH(entry, &machine->io_list, entry) {
		if (entry->space != space || entry->direction != VMM_IO_WRITE ||
		    !vmm_io_contains(entry, write->address, write->width))
			continue;
		error = entry->handler.write(vcpu, entry->argument, write);
		if (error != ENOENT)
			break;
	}
	lwkt_reltoken(&machine->token);
	return error;
}

static bool
vmm_io_contains(const struct vmm_io *entry, uint64_t address,
    enum vmm_io_width width)
{
	if (width != VMM_IO_WIDTH_8 && width != VMM_IO_WIDTH_16 &&
	    width != VMM_IO_WIDTH_32 && width != VMM_IO_WIDTH_64)
		return false;
	return address >= entry->base && (uint64_t)width <= entry->size &&
	    address - entry->base <= entry->size - (uint64_t)width;
}
