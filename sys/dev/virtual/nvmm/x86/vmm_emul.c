/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * x86 MMIO instruction emulation for the VMM core.
 *
 * Copyright (c) 2018-2021 Maxime Villard, m00nbsd.net
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDER AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 *
 * Adapted from libnvmm memory assist for synchronous APIC accesses.
 */
#include <sys/errno.h>
#include <sys/bitops.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <sys/systm.h>

#include <machine/pmap.h>
#include <machine/specialreg.h>

#include <vm/vm.h>
#include <vm/vm_extern.h>
#include <vm/vm_map.h>
#include <vm/vm_param.h>
#include <vm/vm_page.h>

#include "../vmm_internal.h"
#include "../vmm_io.h"
#include "vmm_emul.h"
#include "vmm_interrupt.h"

/* Private libnvmm protection bits, distinct from host vm_prot_t. */
#define NVMM_PROT_READ		0x01
#define NVMM_PROT_WRITE		0x02
#define NVMM_PROT_EXEC		0x04
#define NVMM_PROT_USER		0x08
#define NVMM_PROT_ALL		0x0f
typedef uint64_t nvmm_prot_t;

/* Private view used only while executing one libnvmm instruction. */
struct nvmm_mem;
struct nvmm_vcpu {
	struct nvmm_cpu *cpu;
	struct nvmm_vcpu_state *state;
	struct nvmm_vcpu_exit *exit;
	struct {
		void (*mem)(struct nvmm_mem *);
	} cbs;
	int error;
};

struct nvmm_mem {
	struct nvmm_machine *mach;
	struct nvmm_vcpu *vcpu;
	gpaddr_t gpa;
	bool write;
	size_t size;
	uint8_t *data;
};

#include "../../../../../lib/libnvmm/libnvmm_x86.c"

static vm_page_t
vmm_emul_hold_page(struct nvmm_machine *mach, gpaddr_t gpa)
{
	int error;

	if (gpa >= mach->gpa_end)
		return NULL;
	return vm_fault_page(&mach->vm->vm_map, trunc_page(gpa),
	    VM_PROT_READ, VM_FAULT_NORMAL, &error, NULL);
}

/* Hold only the current table. The PAE root may start within a page. */
static int
x86_map_pagetable(struct nvmm_machine *mach, walk_ctx_t *ctx,
    gpaddr_t gpa, uintptr_t *hva, nvmm_prot_t *prot)
{
	if (ctx->page != NULL)
		vm_page_unhold(ctx->page);
	ctx->page = vmm_emul_hold_page(mach, gpa);
	if (ctx->page == NULL)
		return EFAULT;
	*hva = PHYS_TO_DMAP(VM_PAGE_TO_PHYS(ctx->page)) + (gpa & PAGE_MASK);
	*prot = NVMM_PROT_READ;
	return 0;
}

size_t
vmm_fetch_instruction(struct nvmm_machine *machine,
    const struct nvmm_vcpu_state *state, uint64_t gva, uint8_t *data,
    size_t size)
{
	gpaddr_t gpa;
	nvmm_prot_t prot;
	size_t chunk, fetched;

	if (machine == NULL || state == NULL || data == NULL || size == 0)
		return 0;
	size = MIN(size, 15);
	fetched = 0;
	while (size != 0) {
		vm_page_t page;

		if (x86_gva_to_gpa(machine, state, gva, &gpa,
		    NVMM_PROT_READ | NVMM_PROT_EXEC, &prot) != EMUL_SUCCESS)
			break;
		page = vmm_emul_hold_page(machine, gpa);
		if (page == NULL)
			break;
		chunk = MIN(size, PAGE_SIZE - (size_t)(gpa & PAGE_MASK));
		bcopy((const void *)(PHYS_TO_DMAP(VM_PAGE_TO_PHYS(page)) +
		    (gpa & PAGE_MASK)), data, chunk);
		vm_page_unhold(page);
		fetched += chunk;
		if (gva > UINT64_MAX - chunk)
			break;
		gva += chunk;
		data += chunk;
		size -= chunk;
	}
	return fetched;
}

static void
vmm_emul_mmio(struct nvmm_mem *mem)
{
	struct nvmm_vcpu *vcpu = mem->vcpu;
	uint32_t value = 0;

	if (!vcpu->error && mem->mach->owner == NULL &&
	    (mem->mach->irqchip == NULL ||
	    !vmm_irqchip_reserved(false, mem->gpa, mem->gpa + 1))) {
		if (mem->size > sizeof(uint64_t)) {
			vcpu->error = EOPNOTSUPP;
		} else if (mem->write) {
			struct vmm_io_write io = { mem->gpa, mem->size, 0 };

			memcpy(&io.value, mem->data, mem->size);
			vcpu->error = vmm_io_dispatch_write(mem->mach, vcpu->cpu,
			    VMM_IO_MMIO, &io);
		} else {
			struct vmm_io_read io = { mem->gpa, mem->size, 0 };

			vcpu->error = vmm_io_dispatch_read(vcpu->cpu, VMM_IO_MMIO,
			    &io);
			memcpy(mem->data, &io.value, mem->size);
		}
		return;
	}

	/* The shared executor finishes the operation even on read failure. */
	if (vcpu->error || mem->size != sizeof(value)) {
		if (!mem->write)
			memset(mem->data, 0, mem->size);
		if (!vcpu->error)
			vcpu->error = EOPNOTSUPP;
		return;
	}
	if (mem->write)
		memcpy(&value, mem->data, sizeof(value));
	vcpu->error = mem->mach->irqchip->vcpu_mmio(vcpu->cpu, mem->gpa,
	    mem->write, &value);
	if (vcpu->error == ENOENT)
		vcpu->error = EOPNOTSUPP;
	if (!mem->write) {
		if (vcpu->error)
			value = 0;
		memcpy(mem->data, &value, sizeof(value));
	}
}

/* MOVS has two operands. The other one may be ordinary guest RAM. */
static emul_status_t
vmm_emul_movs(struct nvmm_mem *mem, gvaddr_t gva)
{
	struct nvmm_machine *mach = mem->mach;
	struct nvmm_vcpu *vcpu = mem->vcpu;
	nvmm_prot_t prot, want;
	size_t remaining = mem->size;
	vm_prot_t access;

	want = mem->write ? NVMM_PROT_WRITE : NVMM_PROT_READ;
	access = mem->write ? VM_PROT_WRITE : VM_PROT_READ;
	while (remaining != 0) {
		void *handle = NULL;
		vm_paddr_t pa;
		uint64_t page;
		size_t offset;

		if (x86_gva_to_gpa(mach, vcpu->state, gva, &mem->gpa,
		    want, &prot) != EMUL_SUCCESS) {
			vcpu->error = EFAULT;
			return EMUL_ERROR;
		}
		page = trunc_page(mem->gpa);
		offset = mem->gpa & PAGE_MASK;
		mem->size = MIN(remaining, PAGE_SIZE - offset);
		if (vm_fault(&mach->vm->vm_map, page, access,
		    mem->write ? VM_FAULT_DIRTY : VM_FAULT_NORMAL) != KERN_SUCCESS) {
			vmm_emul_mmio(mem);
			if (vcpu->error)
				return EMUL_ERROR;
		} else {
			pa = pmap_extract(&mach->vm->vm_pmap, page, &handle);
			if (pa == 0) {
				pmap_extract_done(handle);
				vcpu->error = EFAULT;
				return EMUL_ERROR;
			}
			if (mem->write)
				memcpy((void *)(PHYS_TO_DMAP(pa) + offset),
				    mem->data, mem->size);
			else
				memcpy(mem->data, (const void *)(PHYS_TO_DMAP(pa) +
				    offset), mem->size);
			pmap_extract_done(handle);
		}
		gva += mem->size;
		mem->data += mem->size;
		remaining -= mem->size;
	}
	return EMUL_SUCCESS;
}

static emul_status_t
read_guest_memory(struct nvmm_machine *mach, struct nvmm_vcpu *vcpu,
    gvaddr_t gva, uint8_t *data, size_t size, size_t *done __unused,
    bool for_exec __unused)
{
	struct nvmm_mem mem = {
		.mach = mach, .vcpu = vcpu, .data = data, .size = size
	};

	return vmm_emul_movs(&mem, gva);
}

static emul_status_t
write_guest_memory(struct nvmm_machine *mach, struct nvmm_vcpu *vcpu,
    gvaddr_t gva, uint8_t *data, size_t size, size_t *done __unused)
{
	struct nvmm_mem mem = {
		.mach = mach, .vcpu = vcpu, .data = data, .size = size,
		.write = true
	};

	return vmm_emul_movs(&mem, gva);
}

int
vmm_emul_memory(struct nvmm_cpu *cpu, struct nvmm_vcpu_exit *exit)
{
	struct nvmm_vcpu_state *state = &cpu->comm->state;
	struct nvmm_vcpu vcpu = {
		.cpu = cpu, .state = state, .exit = exit, .cbs.mem = vmm_emul_mmio
	};
	struct x86_instr instr;
	uint64_t saved[NVMM_X64_NGPR], count = 0;
	emul_status_t status;
	bool repeat;

	if (exit->u.mem.inst_len == 0 ||
	    exit->u.mem.inst_len > sizeof(exit->u.mem.inst_bytes) ||
	    x86_decode(exit->u.mem.inst_bytes, exit->u.mem.inst_len,
	    &instr, state) != 0)
		return EOPNOTSUPP;

	/* Never replay a device side effect after a partial instruction. */
	if (cpu->machine->owner == NULL && (cpu->machine->irqchip == NULL ||
	    !vmm_irqchip_handles(exit)) &&
	    (instr.emul != &x86_emul_mov || instr.opcode->movs ||
	    instr.legpref.lock ||
	    (exit->u.mem.gpa & PAGE_MASK) > PAGE_SIZE - instr.operand_size))
		return EOPNOTSUPP;

	/* Execute at most one iteration before checking for host work. */
	repeat = is_repeated_insn(&instr);
	if (repeat) {
		count = rep_get_cnt(state, instr.address_size);
		if (count == 0) {
			state->gprs[NVMM_X64_GPR_RIP] += instr.len;
			return 0;
		}
	}
	memcpy(saved, state->gprs, sizeof(saved));
	if (instr.opcode->movs)
		status = assist_mem_double_movs(cpu->machine, &vcpu, &instr);
	else
		status = assist_mem_single(cpu->machine, &vcpu, &instr);
	if (status != EMUL_SUCCESS || vcpu.error) {
		memcpy(state->gprs, saved, sizeof(saved));
		return vcpu.error ? vcpu.error : EOPNOTSUPP;
	}
	if (repeat)
		rep_set_cnt(state, instr.address_size, --count);
	if (count == 0)
		state->gprs[NVMM_X64_GPR_RIP] += instr.len;
	return 0;
}

/* Native NVMM may consume a single MOV store, never a partial emulation. */
bool
vmm_decode_store(struct nvmm_machine *mach, struct nvmm_vcpu_state *state,
    const struct nvmm_vcpu_exit *exit, uint32_t *width, uint64_t *value,
    uint64_t *nextpc)
{
	struct x86_instr instr;
	uint8_t bytes[sizeof(exit->u.mem.inst_bytes)];
	size_t len = exit->u.mem.inst_len;
	uint64_t rip = state->gprs[NVMM_X64_GPR_RIP];

	if (len == 0) {
		uint64_t base = state->segs[NVMM_X64_SEG_CS].attrib.l ?
		    0 : state->segs[NVMM_X64_SEG_CS].base;

		if (rip > UINT64_MAX - base)
			return false;
		len = vmm_fetch_instruction(mach, state, base + rip,
		    bytes, sizeof(bytes));
	} else if (len <= sizeof(bytes)) {
		memcpy(bytes, exit->u.mem.inst_bytes, len);
	} else {
		return false;
	}
	if (len == 0 || x86_decode(bytes, len, &instr, state) != 0 ||
	    instr.emul != &x86_emul_mov || instr.legpref.lock ||
	    instr.legpref.rep || instr.legpref.repn ||
	    !(instr.opcode->todmo || (instr.opcode->regtorm &&
	    instr.regmodrm.mod != 3)))
		return false;
	*width = instr.operand_size;
	if ((exit->u.mem.gpa & PAGE_MASK) > PAGE_SIZE - *width)
		return false;
	if (instr.src.type == STORE_REG) {
		const struct x86_reg *reg = instr.src.u.reg;

		*value = __SHIFTOUT(state->gprs[reg->num], reg->mask);
	} else if (instr.src.type == STORE_IMM) {
		/* DATAMATCH compares the store, not the extended immediate. */
		*value = instr.src.u.imm.data & size_to_mask(*width);
	} else {
		return false;
	}
	*nextpc = rip + instr.len;
	return true;
}
