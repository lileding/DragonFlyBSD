/* SPDX-License-Identifier: BSD-2-Clause */
#include <sys/types.h>
#include <sys/mman.h>
#include <assert.h>
#include <err.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <nvmm.h>

static void
execute(struct nvmm_machine *mach, struct nvmm_vcpu *cpu, unsigned start,
    uint64_t expected)
{
	assert(nvmm_vcpu_getstate(mach, cpu, NVMM_X64_STATE_GPRS) == 0);
	cpu->state->gprs[NVMM_X64_GPR_RIP] = start;
	cpu->state->gprs[NVMM_X64_GPR_RAX] = 3;
	cpu->state->gprs[NVMM_X64_GPR_RCX] = 1000000;
	assert(nvmm_vcpu_setstate(mach, cpu, NVMM_X64_STATE_GPRS) == 0);
	do {
		if (nvmm_vcpu_run(mach, cpu) == -1)
			err(1, "run");
	} while (cpu->exit->reason == NVMM_VCPU_EXIT_NONE);
	if (cpu->exit->reason != expected && cpu->exit->reason == NVMM_VCPU_EXIT_MEMORY) {
		struct nvmm_vcpu_state *state = cpu->state;
		warnx("GPA %#jx prot %x CS %#jx RIP %#jx RCX %ju RAX %#jx",
		    (uintmax_t)cpu->exit->u.mem.gpa, cpu->exit->u.mem.prot,
		    (uintmax_t)state->segs[NVMM_X64_SEG_CS].base,
		    (uintmax_t)state->gprs[NVMM_X64_GPR_RIP],
		    (uintmax_t)state->gprs[NVMM_X64_GPR_RCX],
		    (uintmax_t)state->gprs[NVMM_X64_GPR_RAX]);
	}
	if (cpu->exit->reason != expected)
		errx(1, "offset %u: exit %#jx, expected %#jx", start,
		    (uintmax_t)cpu->exit->reason, (uintmax_t)expected);
}

/* Stop an in-flight OUT loop by withdrawing its doorbell. */
static void *
withdraw(void *arg)
{
	struct nvmm_ctl_ioevent *req = arg;
	uint64_t count;

	while (read(req->fd, &count, sizeof(count)) == -1) {
		assert(errno == EAGAIN);
		sched_yield();
	}
	assert(count != 0);
	assert(nvmm_ctl(NVMM_CTL_IOEVENT_UNBIND, req, sizeof(*req)) == 0);
	return NULL;
}

int
main(int argc, char **argv)
{
	/* Real mode: OUT; LOOP with ECX; HLT. MOV [0x8000], AX; LOOP; HLT. */
	const uint8_t code[] = {
		0xe6, 0x80, 0x67, 0xe2, 0xfb, 0xf4,
		0xa3, 0x00, 0x80, 0x67, 0xe2, 0xfa, 0xf4,
		0xa1, 0x00, 0x80, 0xf4,
		0xc7, 0x06, 0x00, 0x80, 0x34, 0x12, 0xf4,
		0xe6, 0x80, 0xeb, 0xfc, /* OUT; JMP back */
		0xf3, 0xa3, 0x00, 0x80, 0xf4, /* REP MOV is not a doorbell. */
		0xc7, 0x06, 0x00, 0x80, 0x34, 0x92, 0xf4, /* MOV word 0x9234 */
	};
	struct nvmm_machine mach;
	struct nvmm_vcpu cpu;
	struct nvmm_ctl_notify notify = { .fd = -1 };
	struct nvmm_ctl_ioevent port = {
		.address = 0x80, .width = 1, .value = 3,
		.flags = NVMM_IOEVENT_PIO | NVMM_IOEVENT_DATAMATCH,
	};
	struct nvmm_ctl_ioevent mem = { .address = 0x8000 };
	uintptr_t hva;
	uint64_t count;
	const gpaddr_t gpa = 0xffff0000;

	alarm(60);
	assert(nvmm_init() == 0);
	assert(nvmm_machine_create(&mach) == 0);
	assert(nvmm_vcpu_create(&mach, 0, &cpu) == 0);
	hva = (uintptr_t)mmap(NULL, 4096, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE, -1, 0);
	assert((void *)hva != MAP_FAILED);
	assert(nvmm_hva_map(&mach, hva, 4096) == 0);
	assert(nvmm_gpa_map(&mach, hva, gpa, 4096, PROT_READ | PROT_EXEC) == 0);
	memcpy((void *)hva, code, sizeof(code));
	execute(&mach, &cpu, 0, NVMM_VCPU_EXIT_IO);
	execute(&mach, &cpu, 6, NVMM_VCPU_EXIT_MEMORY);
	puts("PASS native exits");
	if (argc == 2 && strcmp(argv[1], "native") == 0)
		goto done;
	if (nvmm_ctl(NVMM_CTL_NOTIFY_CREATE, &notify, sizeof(notify)) == -1)
		err(1, "notify create");
	execute(&mach, &cpu, 0, NVMM_VCPU_EXIT_IO);
	port.fd = mem.fd = notify.fd;
	port.machid = mem.machid = mach.machid;
	assert(nvmm_ctl(NVMM_CTL_IOEVENT_BIND, &port, sizeof(port)) == 0);
	assert(nvmm_ctl(NVMM_CTL_IOEVENT_BIND, &port, sizeof(port)) == -1);
	assert(errno == EEXIST);
	execute(&mach, &cpu, 0, NVMM_VCPU_EXIT_HALTED);
	assert(read(notify.fd, &count, 8) == 8 && count == 1000000);
	assert(nvmm_ctl(NVMM_CTL_IOEVENT_UNBIND, &port, sizeof(port)) == 0);
	execute(&mach, &cpu, 0, NVMM_VCPU_EXIT_IO);
	port.value = 4;
	assert(nvmm_ctl(NVMM_CTL_IOEVENT_BIND, &port, sizeof(port)) == 0);
	execute(&mach, &cpu, 0, NVMM_VCPU_EXIT_IO);
	puts("PASS PIO 1000000 and datamatch");
	assert(nvmm_ctl(NVMM_CTL_IOEVENT_BIND, &mem, sizeof(mem)) == 0);
	execute(&mach, &cpu, 13, NVMM_VCPU_EXIT_MEMORY);
	execute(&mach, &cpu, 28, NVMM_VCPU_EXIT_MEMORY);
	execute(&mach, &cpu, 6, NVMM_VCPU_EXIT_HALTED);
	execute(&mach, &cpu, 17, NVMM_VCPU_EXIT_HALTED);
	assert(read(notify.fd, &count, 8) == 8 && count == 1000001);
	assert(nvmm_ctl(NVMM_CTL_IOEVENT_UNBIND, &mem, sizeof(mem)) == 0);
	mem.width = 2;
	mem.flags = NVMM_IOEVENT_DATAMATCH;
	mem.value = 0x9234;
	assert(nvmm_ctl(NVMM_CTL_IOEVENT_BIND, &mem, sizeof(mem)) == 0);
	execute(&mach, &cpu, 6, NVMM_VCPU_EXIT_MEMORY);
	execute(&mach, &cpu, 17, NVMM_VCPU_EXIT_MEMORY);
	execute(&mach, &cpu, 33, NVMM_VCPU_EXIT_HALTED);
	assert(read(notify.fd, &count, 8) == 8 && count == 1);
	assert(close(notify.fd) == 0);
	execute(&mach, &cpu, 0, NVMM_VCPU_EXIT_IO);
	execute(&mach, &cpu, 6, NVMM_VCPU_EXIT_MEMORY);
	puts("PASS MMIO 1000001 and close");
	/* Reuse the descriptor number, not the old binding. */
	assert(nvmm_ctl(NVMM_CTL_NOTIFY_CREATE, &notify, sizeof(notify)) == 0);
	port.fd = notify.fd;
	port.value = 3;
	for (int i = 0; i < 100; i++) {
		pthread_t thread;

		assert(nvmm_ctl(NVMM_CTL_IOEVENT_BIND, &port, sizeof(port)) == 0);
		assert(pthread_create(&thread, NULL, withdraw, &port) == 0);
		execute(&mach, &cpu, 24, NVMM_VCPU_EXIT_IO);
		assert(pthread_join(thread, NULL) == 0);
		if (read(port.fd, &count, sizeof(count)) == -1)
			assert(errno == EAGAIN);
	}
	assert(nvmm_ctl(NVMM_CTL_IOEVENT_BIND, &port, sizeof(port)) == 0);
	puts("PASS concurrent unbind (100 rounds)");
done:
	assert(nvmm_vcpu_destroy(&mach, &cpu) == 0);
	assert(nvmm_gpa_unmap(&mach, hva, gpa, 4096) == 0);
	assert(nvmm_hva_unmap(&mach, hva, 4096) == 0);
	assert(nvmm_machine_destroy(&mach) == 0);
	if (notify.fd >= 0) {
		assert(nvmm_machine_create(&mach) == 0);
		port.machid = mach.machid;
		assert(nvmm_ctl(NVMM_CTL_IOEVENT_BIND, &port, sizeof(port)) == 0);
		assert(nvmm_ctl(NVMM_CTL_IOEVENT_UNBIND, &port, sizeof(port)) == 0);
		port.address = 0x20;
		assert(nvmm_ctl(NVMM_CTL_IOEVENT_BIND, &port, sizeof(port)) == 0);
		assert(nvmm_machine_configure(&mach, NVMM_MACH_CONF_IRQCHIP,
		    NULL) == -1 && errno == EBUSY);
		assert(nvmm_ctl(NVMM_CTL_IOEVENT_UNBIND, &port, sizeof(port)) == 0);
		assert(nvmm_machine_configure(&mach, NVMM_MACH_CONF_IRQCHIP,
		    NULL) == 0);
		assert(nvmm_ctl(NVMM_CTL_IOEVENT_BIND, &port, sizeof(port)) == -1 &&
		    errno == EBUSY);
		mem.machid = mach.machid;
		mem.address = 0xfee00000;
		mem.fd = notify.fd;
		assert(nvmm_ctl(NVMM_CTL_IOEVENT_BIND, &mem, sizeof(mem)) == -1 &&
		    errno == EBUSY);
		port.address = 0x80;
		assert(nvmm_ctl(NVMM_CTL_IOEVENT_BIND, &port, sizeof(port)) == 0);
		assert(nvmm_machine_destroy(&mach) == 0);
		assert(close(notify.fd) == 0);
		puts("PASS machine teardown with live fd");
	}
	return 0;
}
