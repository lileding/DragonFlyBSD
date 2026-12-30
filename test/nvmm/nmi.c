/* SPDX-License-Identifier: BSD-2-Clause */
#include <sys/param.h>
#include <sys/mman.h>
#include <assert.h>
#include <err.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <nvmm.h>

static void
expect_port(struct nvmm_machine *mach, struct nvmm_vcpu *cpu, uint16_t port)
{
	do {
		if (nvmm_vcpu_run(mach, cpu) == -1)
			err(1, "run");
	} while (cpu->exit->reason == NVMM_VCPU_EXIT_NONE);
	if (cpu->exit->reason != NVMM_VCPU_EXIT_IO ||
	    cpu->exit->u.io.in || cpu->exit->u.io.port != port)
		errx(1, "expected port %#x, got exit %#jx", port,
		    (uintmax_t)cpu->exit->reason);
	assert(nvmm_vcpu_getstate(mach, cpu, NVMM_X64_STATE_GPRS) == 0);
	cpu->state->gprs[NVMM_X64_GPR_RIP] = cpu->exit->u.io.npc;
	assert(nvmm_vcpu_setstate(mach, cpu, NVMM_X64_STATE_GPRS) == 0);
}

int
main(void)
{
	static const uint8_t code[] = {
		[4 * 2] = 0, 0xb, 0, 0,
		[0x400] = 0xfa, 0xe6, 0x80, 0xe6, 0x81, 0xe6, 0x82,
		[0xb00] = 0xe6, 0x94, 0xcf,
	};
	struct nvmm_machine mach;
	struct nvmm_vcpu cpu;
	uintptr_t mem;
	int prot = PROT_READ | PROT_WRITE | PROT_EXEC;

	alarm(10);
	assert(nvmm_init() == 0);
	assert(nvmm_machine_create(&mach) == 0);
	assert(nvmm_machine_configure(&mach, NVMM_MACH_CONF_IRQCHIP, NULL) == 0);
	mem = (uintptr_t)mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE, -1, 0);
	assert((void *)mem != MAP_FAILED);
	assert(nvmm_hva_map(&mach, mem, PAGE_SIZE) == 0);
	assert(nvmm_gpa_map(&mach, mem, 0, PAGE_SIZE, prot) == 0);
	memcpy((void *)mem, code, sizeof(code));

	assert(nvmm_vcpu_create(&mach, 0, &cpu) == 0);
	assert(nvmm_vcpu_getstate(&mach, &cpu,
	    NVMM_X64_STATE_GPRS | NVMM_X64_STATE_SEGS) == 0);
	cpu.state->segs[NVMM_X64_SEG_CS].selector = 0;
	cpu.state->segs[NVMM_X64_SEG_CS].base = 0;
	cpu.state->segs[NVMM_X64_SEG_DS].limit = UINT32_MAX;
	cpu.state->segs[NVMM_X64_SEG_DS].attrib.g = 1;
	cpu.state->segs[NVMM_X64_SEG_ES] = cpu.state->segs[NVMM_X64_SEG_DS];
	cpu.state->segs[NVMM_X64_SEG_SS] = cpu.state->segs[NVMM_X64_SEG_DS];
	cpu.state->gprs[NVMM_X64_GPR_RIP] = 0x400;
	cpu.state->gprs[NVMM_X64_GPR_RSP] = 0xf00;
	assert(nvmm_vcpu_setstate(&mach, &cpu,
	    NVMM_X64_STATE_GPRS | NVMM_X64_STATE_SEGS) == 0);

	expect_port(&mach, &cpu, 0x80);
	/* The irqchip must consume its own NMI window, and only its own. */
	assert(nvmm_machine_signal_msi(&mach, 0xfee00000, 0x400) == 0);
	expect_port(&mach, &cpu, 0x94);
	expect_port(&mach, &cpu, 0x81);

	cpu.event->type = NVMM_VCPU_EVENT_INTR;
	cpu.event->vector = 2;
	assert(nvmm_vcpu_inject(&mach, &cpu) == 0);
	expect_port(&mach, &cpu, 0x94);
	do {
		assert(nvmm_vcpu_run(&mach, &cpu) == 0);
	} while (cpu.exit->reason == NVMM_VCPU_EXIT_NONE);
	assert(cpu.exit->reason == NVMM_VCPU_EXIT_NMI_READY);
	expect_port(&mach, &cpu, 0x82);
	puts("internal and external NMI windows: PASS");

	assert(nvmm_vcpu_destroy(&mach, &cpu) == 0);
	assert(nvmm_gpa_unmap(&mach, mem, 0, PAGE_SIZE) == 0);
	assert(nvmm_hva_unmap(&mach, mem, PAGE_SIZE) == 0);
	assert(nvmm_machine_destroy(&mach) == 0);
	return 0;
}
