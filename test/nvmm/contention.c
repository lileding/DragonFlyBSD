/* SPDX-License-Identifier: BSD-2-Clause */
#include <sys/param.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <assert.h>
#include <err.h>
#include <nvmm.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern const char guest[], guest_end[];

struct worker {
	struct nvmm_machine *mach;
	struct nvmm_vcpu cpu;
	uint8_t *stop;
};

static void
run_to(struct worker *w, uint16_t port)
{
	struct nvmm_vcpu *cpu = &w->cpu;

	do {
		if (nvmm_vcpu_run(w->mach, cpu) == -1)
			err(1, "run");
	} while (cpu->exit->reason == NVMM_VCPU_EXIT_NONE);
	if (cpu->exit->reason != NVMM_VCPU_EXIT_IO ||
	    cpu->exit->u.io.in || cpu->exit->u.io.port != port)
		errx(1, "cpu %u: expected port %#x, got exit %#jx port %#x",
		    cpu->cpuid, port, (uintmax_t)cpu->exit->reason,
		    cpu->exit->u.io.port);
	assert(nvmm_vcpu_getstate(w->mach, cpu, NVMM_X64_STATE_GPRS) == 0);
	cpu->state->gprs[NVMM_X64_GPR_RIP] = cpu->exit->u.io.npc;
	assert(nvmm_vcpu_setstate(w->mach, cpu, NVMM_X64_STATE_GPRS) == 0);
}

static void
start(struct worker *w, unsigned id)
{
	struct nvmm_vcpu *cpu = &w->cpu;
	struct nvmm_vcpu_state *s = cpu->state;

	if (id == 0) {
		assert(nvmm_vcpu_getstate(w->mach, cpu, NVMM_X64_STATE_SEGS |
		    NVMM_X64_STATE_GPRS) == 0);
		s->segs[NVMM_X64_SEG_CS].selector = 0;
		s->segs[NVMM_X64_SEG_CS].base = 0;
		s->gprs[NVMM_X64_GPR_RIP] = 0;
		assert(nvmm_vcpu_setstate(w->mach, cpu, NVMM_X64_STATE_SEGS |
		    NVMM_X64_STATE_GPRS) == 0);
	}
	run_to(w, 0x80);
	assert(nvmm_vcpu_getstate(w->mach, cpu, NVMM_X64_STATE_SEGS) == 0);
	s->segs[NVMM_X64_SEG_DS].limit = UINT32_MAX;
	s->segs[NVMM_X64_SEG_DS].attrib.g = 1;
	s->gprs[NVMM_X64_GPR_RDX] = id;
	s->gprs[NVMM_X64_GPR_RBX] = 0x900 + id * 16;
	s->gprs[NVMM_X64_GPR_RSP] = 0x1000 - id * 512;
	assert(nvmm_vcpu_setstate(w->mach, cpu, NVMM_X64_STATE_SEGS |
	    NVMM_X64_STATE_GPRS) == 0);
	run_to(w, 0x81);
}

static void *
run_cpu(void *arg)
{
	run_to(arg, 0x82);
	return NULL;
}

static void *
inject(void *arg)
{
	struct worker *w = arg;

	while (!__atomic_load_n(w->stop, __ATOMIC_ACQUIRE)) {
		assert(nvmm_machine_set_irq_line(w->mach, 17, 1) == 0);
		assert(nvmm_machine_signal_msi(w->mach, 0xfee01000, 0x51) == 0);
		assert(nvmm_machine_set_irq_line(w->mach, 17, 0) == 0);
		/* Leave time for the lower-priority IPIs to run. */
		usleep(50);
	}
	return NULL;
}

static void *
host_load(void *arg)
{
	struct worker *w = arg;
	struct rusage usage;

	while (!__atomic_load_n(w->stop, __ATOMIC_ACQUIRE)) {
		assert(nvmm_machine_set_irq_line(w->mach, 23, 1) == 0);
		assert(getrusage(RUSAGE_SELF, &usage) == 0);
		assert(nvmm_machine_set_irq_line(w->mach, 23, 0) == 0);
	}
	return NULL;
}

int
main(int argc, char **argv)
{
	struct nvmm_machine mach;
	struct worker w[2];
	pthread_t threads[4];
	uint32_t previous[4] = { 0 };
	const unsigned offset[] = { 0x900, 0x910, 0x914, 0x908 };
	unsigned rounds = argc == 1 ? 1 : atoi(argv[1]);
	uintptr_t mem;

	assert(rounds > 0 && rounds <= 3600);
	alarm(5 * rounds + 15);
	assert(nvmm_init() == 0);
	assert(nvmm_machine_create(&mach) == 0);
	assert(nvmm_machine_configure(&mach, NVMM_MACH_CONF_IRQCHIP, NULL) == 0);
	mem = (uintptr_t)mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE, -1, 0);
	assert((void *)mem != MAP_FAILED);
	assert(nvmm_hva_map(&mach, mem, PAGE_SIZE) == 0);
	assert(nvmm_gpa_map(&mach, mem, 0, PAGE_SIZE,
	    PROT_READ | PROT_WRITE | PROT_EXEC) == 0);
	assert((uintptr_t)guest_end - (uintptr_t)guest < 0x900);
	memcpy((void *)mem, guest, (uintptr_t)guest_end - (uintptr_t)guest);
	for (unsigned i = 0; i < 2; i++) {
		w[i].mach = &mach;
		w[i].stop = (uint8_t *)(mem + 0x920);
		assert(nvmm_vcpu_create(&mach, i, &w[i].cpu) == 0);
	}
	start(&w[0], 0);
	start(&w[1], 1);
	assert(pthread_create(&threads[0], NULL, run_cpu, &w[0]) == 0);
	assert(pthread_create(&threads[1], NULL, run_cpu, &w[1]) == 0);
	assert(pthread_create(&threads[2], NULL, inject, &w[0]) == 0);
	assert(pthread_create(&threads[3], NULL, host_load, &w[0]) == 0);
	/* Interrupts coalesce. Require progress, not one ISR per request. */
	for (unsigned i = 0; i < rounds; i++) {
		sleep(5);
		for (unsigned j = 0; j < nitems(offset); j++) {
			uint32_t count = __atomic_load_n(
			    (uint32_t *)(mem + offset[j]), __ATOMIC_ACQUIRE);
			if (count == previous[j])
				errx(1, "counter %#x stalled at %u", offset[j], count);
			previous[j] = count;
		}
		printf("%us: IPI %u/%u MSI %u GSI %u\n", (i + 1) * 5,
		    previous[0], previous[1], previous[2], previous[3]);
		fflush(stdout);
	}
	__atomic_store_n(w[0].stop, 1, __ATOMIC_RELEASE);
	for (unsigned i = 0; i < nitems(threads); i++)
		assert(pthread_join(threads[i], NULL) == 0);
	for (unsigned i = 0; i < 2; i++)
		assert(nvmm_vcpu_destroy(&mach, &w[i].cpu) == 0);
	assert(nvmm_gpa_unmap(&mach, mem, 0, PAGE_SIZE) == 0);
	assert(nvmm_hva_unmap(&mach, mem, PAGE_SIZE) == 0);
	assert(nvmm_machine_destroy(&mach) == 0);
	puts("LAPIC contention: PASS");
	return 0;
}
