/* SPDX-License-Identifier: BSD-2-Clause */
#include <sys/param.h>
#include <sys/mman.h>
#include <assert.h>
#include <cpuid.h>
#include <err.h>
#include <nvmm.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern const char guest[], guest_end[], irq[], gp[], bad_write[];
extern const char outer[], inner[], after_drop[], after_shadow[];
extern const char after_reopen[], after_nested[];

#define GUEST_BASE 0x6000
#define GUEST_ADDR(label) (GUEST_BASE + ((uintptr_t)(label) - (uintptr_t)guest))

static void
setup(struct nvmm_vcpu_state *s, uintptr_t mem)
{
	uint64_t *pml4 = (void *)(mem + 0x1000);
	uint64_t *pdpt = (void *)(mem + 0x2000);
	uint64_t *ram = (void *)(mem + 0x3000);
	uint64_t *mmio = (void *)(mem + 0x4000);
	uint64_t *idt = (void *)(mem + 0x5000);
	uint64_t *gdt = (void *)(mem + 0x5800);
	struct nvmm_x64_state_seg *cs = &s->segs[NVMM_X64_SEG_CS];
	size_t guest_size = (uintptr_t)guest_end - (uintptr_t)guest;

	/* Identity-map low RAM and the LAPIC using 2 MiB pages. */
	pml4[0] = 0x2003;
	pdpt[0] = 0x3003;
	pdpt[3] = 0x4003;
	ram[0] = 0x83;
	mmio[(0xfee00000U >> 21) & 511] = 0xfee00083;
	s->crs[NVMM_X64_CR_CR3] = 0x1000;
	s->crs[NVMM_X64_CR_CR4] = 1 << 5;	/* PAE */
	s->crs[NVMM_X64_CR_CR0] = 0x80000011;	/* PG | ET | PE */
	s->msrs[NVMM_X64_MSR_EFER] = 0x500;	/* LMA | LME */

	gdt[1] = 0x00af9b000000ffffULL;
	gdt[2] = 0x00cf93000000ffffULL;
	s->segs[NVMM_X64_SEG_GDT].base = 0x5800;
	s->segs[NVMM_X64_SEG_GDT].limit = 23;
	cs->selector = 8;
	cs->base = 0;
	cs->limit = UINT32_MAX;
	cs->attrib.g = cs->attrib.l = 1;
	cs->attrib.type = 11;
	s->segs[NVMM_X64_SEG_SS].selector = 16;
	s->segs[NVMM_X64_SEG_TR].attrib.type = 11;

	/* All interrupt gates point below 64 KiB, selector 8. */
	assert(guest_size <= PAGE_SIZE);
	memcpy((void *)(mem + GUEST_BASE), guest, guest_size);
	idt[2 * 0x41] = 0x8e0000080000ULL | GUEST_ADDR(irq);
	idt[2 * 0x51] = 0x8e0000080000ULL | GUEST_ADDR(outer);
	idt[2 * 0x61] = 0x8e0000080000ULL | GUEST_ADDR(inner);
	idt[2 * 13] = 0x8e0000080000ULL | GUEST_ADDR(gp);
	s->segs[NVMM_X64_SEG_IDT].base = 0x5000;
	s->segs[NVMM_X64_SEG_IDT].limit = 0x7ff;
	s->gprs[NVMM_X64_GPR_RSP] = 0x8000;
	s->gprs[NVMM_X64_GPR_RIP] = GUEST_BASE;
}

static void
run(struct nvmm_machine *mach, struct nvmm_vcpu *cpu, uint64_t reason)
{
	do {
		if (nvmm_vcpu_run(mach, cpu) == -1)
			err(1, "run");
	} while (cpu->exit->reason == NVMM_VCPU_EXIT_NONE);
	if (cpu->exit->reason != reason)
		errx(1, "expected exit %#jx, got %#jx", (uintmax_t)reason,
		    (uintmax_t)cpu->exit->reason);
}

static uint64_t
expect_port(struct nvmm_machine *mach, struct nvmm_vcpu *cpu, uint16_t port)
{
	run(mach, cpu, NVMM_VCPU_EXIT_IO);
	if (cpu->exit->u.io.in || cpu->exit->u.io.port != port)
		errx(1, "expected port %#x, got %#x", port, cpu->exit->u.io.port);
	assert(nvmm_vcpu_getstate(mach, cpu, NVMM_X64_STATE_GPRS) == 0);
	cpu->state->gprs[NVMM_X64_GPR_RIP] = cpu->exit->u.io.npc;
	assert(nvmm_vcpu_setstate(mach, cpu, NVMM_X64_STATE_GPRS) == 0);
	return cpu->state->gprs[NVMM_X64_GPR_RAX];
}

int
main(void)
{
	struct nvmm_machine mach;
	struct nvmm_vcpu cpu;
	struct nvmm_vcpu_conf_tpr tpr = { .exit_changed = 1 };
	unsigned int eax, ebx, ecx, edx;
	int vmx;
	const size_t size = 8 * PAGE_SIZE;
	uintptr_t mem;

	alarm(15);
	__cpuid(1, eax, ebx, ecx, edx);
	vmx = (ecx & CPUID_0_01_ECX_VMX) != 0;
	assert(nvmm_init() == 0);
	assert(nvmm_machine_create(&mach) == 0);
	/* Native NVMM accepts the same option without a kernel LAPIC. */
	assert(nvmm_vcpu_create(&mach, 0, &cpu) == 0);
	assert(nvmm_vcpu_configure(&mach, &cpu, NVMM_VCPU_CONF_TPR, &tpr) == 0);
	assert(nvmm_vcpu_destroy(&mach, &cpu) == 0);
	assert(nvmm_machine_configure(&mach, NVMM_MACH_CONF_IRQCHIP, NULL) == 0);
	mem = (uintptr_t)mmap(NULL, size, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE, -1, 0);
	assert((void *)mem != MAP_FAILED);
	assert(nvmm_hva_map(&mach, mem, size) == 0);
	assert(nvmm_gpa_map(&mach, mem, 0, size,
	    PROT_READ | PROT_WRITE | PROT_EXEC) == 0);
	assert(nvmm_vcpu_create(&mach, 0, &cpu) == 0);
	assert(nvmm_vcpu_getstate(&mach, &cpu, NVMM_X64_STATE_ALL) == 0);
	setup(cpu.state, mem);
	assert(nvmm_vcpu_setstate(&mach, &cpu, NVMM_X64_STATE_ALL) == 0);

	assert(expect_port(&mach, &cpu, 0x80) == 0x50);
	assert(cpu.exit->exitstate.cr8 == 5);
	assert(nvmm_vcpu_getstate(&mach, &cpu, NVMM_X64_STATE_CRS) == 0);
	assert(cpu.state->crs[NVMM_X64_CR_CR8] == 5);
	assert(expect_port(&mach, &cpu, 0x81) == 6);
	puts("MOV CR8 and MMIO TPR: PASS");

	/* Check the interrupted RIP, not just eventual delivery. */
	assert(nvmm_machine_signal_msi(&mach, 0xfee00000, 0x41) == 0);
	expect_port(&mach, &cpu, 0x82);
	assert(expect_port(&mach, &cpu, 0x83) == GUEST_ADDR(after_drop));
	assert(cpu.exit->exitstate.cr8 == 3);
	expect_port(&mach, &cpu, 0x84);
	expect_port(&mach, &cpu, 0x87);
	assert(nvmm_machine_signal_msi(&mach, 0xfee00000, 0x41) == 0);
	assert(expect_port(&mach, &cpu, 0x83) == GUEST_ADDR(after_shadow));
	assert(cpu.exit->exitstate.cr8 == 0);
	expect_port(&mach, &cpu, 0x88);
	expect_port(&mach, &cpu, 0x8f);
	assert(nvmm_machine_signal_msi(&mach, 0xfee00000, 0x41) == 0);
	expect_port(&mach, &cpu, 0x90);
	assert(expect_port(&mach, &cpu, 0x83) == GUEST_ADDR(after_reopen));
	assert(cpu.exit->exitstate.cr8 == 3);
	expect_port(&mach, &cpu, 0x91);
	puts("CR8 priority, IF and STI shadow: PASS");

	expect_port(&mach, &cpu, 0x89);
	assert(nvmm_machine_signal_msi(&mach, 0xfee00000, 0x51) == 0);
	expect_port(&mach, &cpu, 0x8a);
	assert(nvmm_machine_signal_msi(&mach, 0xfee00000, 0x41) == 0);
	assert(nvmm_machine_signal_msi(&mach, 0xfee00000, 0x61) == 0);
	assert(expect_port(&mach, &cpu, 0x8b) == GUEST_ADDR(after_nested));
	assert(cpu.exit->exitstate.cr8 == 5);
	expect_port(&mach, &cpu, 0x8c);
	expect_port(&mach, &cpu, 0x83);
	expect_port(&mach, &cpu, 0x8d);
	expect_port(&mach, &cpu, 0x8e);
	puts("nested CR8 and EOI: PASS");

	/* Exercise VMX with both software and hardware IRQchips. */
	if (vmx) {
		assert(nvmm_vcpu_configure(&mach, &cpu, NVMM_VCPU_CONF_TPR,
		    &tpr) == 0);
		run(&mach, &cpu, NVMM_VCPU_EXIT_TPR_CHANGED);
		assert(cpu.exit->exitstate.cr8 == 3);
		tpr.exit_changed = 0;
		assert(nvmm_vcpu_configure(&mach, &cpu, NVMM_VCPU_CONF_TPR,
		    &tpr) == 0);
	}
	assert(expect_port(&mach, &cpu, 0x85) == 2);
	if (vmx)
		puts("VMX TPR notification on/off: PASS");
	assert(expect_port(&mach, &cpu, 0x86) == GUEST_ADDR(bad_write));
	assert(cpu.exit->exitstate.cr8 == 2);
	puts("invalid CR8 write #GP: PASS");

	assert(nvmm_vcpu_destroy(&mach, &cpu) == 0);
	assert(nvmm_gpa_unmap(&mach, mem, 0, size) == 0);
	assert(nvmm_hva_unmap(&mach, mem, size) == 0);
	assert(nvmm_machine_destroy(&mach) == 0);
	return 0;
}
