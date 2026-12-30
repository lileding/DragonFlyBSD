/* SPDX-License-Identifier: BSD-2-Clause */
#include <sys/param.h>
#include <sys/mman.h>
#include <machine/specialreg.h>
#include <assert.h>
#include <nvmm.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "paging.h"

/* Fetch a split MOV, then copy the IOAPIC version to RAM using MOVSD. */
static void
check_mmio(struct nvmm_machine *mach, struct nvmm_vcpu *cpu, void **pages)
{
	static const uint8_t code[] = {
		0xa3, 0, 0x70, 0, 0,	/* MOV [0x7000], EAX */
		0xa5,			/* MOVSD */
		0xe6, 0x80		/* OUT */
	};
	struct nvmm_vcpu_state *s = cpu->state;
	uint32_t *pd = pages[1], *pt = pages[2];

	memset(pd, 0, PAGE_SIZE);
	memset(pt, 0, PAGE_SIZE);
	pd[0] = 0x2003;
	pt[5] = 0x5003;
	pt[6] = 0x6003;
	pt[7] = 0xfec00003;
	pt[8] = 0x4003;
	memcpy((char *)pages[5] + PAGE_SIZE - 2, code, 2);
	memcpy(pages[6], code + 2, sizeof(code) - 2);
	assert(nvmm_vcpu_getstate(mach, cpu, NVMM_X64_STATE_ALL) == 0);
	s->crs[NVMM_X64_CR_CR0] = CR0_PG | CR0_PE | CR0_ET;
	s->crs[NVMM_X64_CR_CR3] = TABLE_GPA;
	s->crs[NVMM_X64_CR_CR4] = 0;
	s->segs[NVMM_X64_SEG_CS].base = 0;
	s->segs[NVMM_X64_SEG_CS].selector = 8;
	s->segs[NVMM_X64_SEG_CS].attrib.type = 11;
	s->segs[NVMM_X64_SEG_CS].attrib.def = 1;
	s->segs[NVMM_X64_SEG_SS].selector = 16;
	s->segs[NVMM_X64_SEG_DS].selector = 16;
	s->segs[NVMM_X64_SEG_ES].selector = 16;
	s->segs[NVMM_X64_SEG_TR].attrib.type = 11;
	s->gprs[NVMM_X64_GPR_RIP] = CODE_GPA + PAGE_SIZE - 2;
	s->gprs[NVMM_X64_GPR_RAX] = 1;
	s->gprs[NVMM_X64_GPR_RSI] = 0x7010;
	s->gprs[NVMM_X64_GPR_RDI] = 0x8000;
	assert(nvmm_vcpu_setstate(mach, cpu, NVMM_X64_STATE_ALL) == 0);
	do {
		assert(nvmm_vcpu_run(mach, cpu) == 0);
	} while (cpu->exit->reason == NVMM_VCPU_EXIT_NONE);
	assert(cpu->exit->reason == NVMM_VCPU_EXIT_IO);
	assert(cpu->exit->u.io.port == 0x80);
	assert(*(uint32_t *)pages[4] == 0x170011);
	puts("32-bit paged IOAPIC MOV and MOVSD: PASS");
}

int
main(void)
{
	struct nvmm_machine mach;
	struct nvmm_vcpu cpu;
	void *pages[7];
	size_t size = 7 * PAGE_SIZE;
	uintptr_t ram;

	alarm(15);
	assert(nvmm_init() == 0);
	assert(nvmm_machine_create(&mach) == 0);
	assert(nvmm_vcpu_create(&mach, 0, &cpu) == 0);
	ram = (uintptr_t)mmap(NULL, size, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE, -1, 0);
	assert((void *)ram != MAP_FAILED);
	assert(nvmm_hva_map(&mach, ram, size) == 0);
	assert(nvmm_gpa_map(&mach, ram, 0, size,
	    PROT_READ | PROT_WRITE | PROT_EXEC) == 0);
	for (unsigned n = 0; n < nitems(pages); n++)
		pages[n] = (void *)(ram + n * PAGE_SIZE);

	for (unsigned i = 0; i < nitems(walks); i++) {
		unsigned bytes = 0;

		setup_walk(i, cpu.state, pages);
		assert(nvmm_vcpu_setstate(&mach, &cpu, NVMM_X64_STATE_ALL) == 0);
		for (unsigned n = 5; n <= 6; n++) {
			nvmm_prot_t prot;
			gpaddr_t gpa;

			if (nvmm_gva_to_gpa(&mach, &cpu, n * PAGE_SIZE,
			    &gpa, &prot) != 0 || !(prot & NVMM_PROT_EXEC))
				break;
			assert(gpa == n * PAGE_SIZE);
			bytes += 2;
		}
		/* The public API checks a read, not an instruction fetch. */
		if (walks[i].cr4 == CR4_SMEP)
			assert(bytes == 4);
		else if (walks[i].cr4 == CR4_SMAP)
			assert(bytes == 0);
		else
			assert(bytes == walks[i].bytes);
		if (walks[i].mode == LEGACY)
			assert(((uint32_t *)pages[2])[5] & 0x20); /* Accessed */
	}
	assert(nvmm_vcpu_destroy(&mach, &cpu) == 0);
	puts("libnvmm paging: PASS");
	assert(nvmm_machine_configure(&mach, NVMM_MACH_CONF_IRQCHIP, NULL) == 0);
	assert(nvmm_vcpu_create(&mach, 0, &cpu) == 0);
	check_mmio(&mach, &cpu, pages);
	assert(nvmm_vcpu_destroy(&mach, &cpu) == 0);
	assert(nvmm_gpa_unmap(&mach, ram, 0, size) == 0);
	assert(nvmm_hva_unmap(&mach, ram, size) == 0);
	assert(nvmm_machine_destroy(&mach) == 0);
	return 0;
}
