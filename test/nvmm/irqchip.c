/* SPDX-License-Identifier: BSD-2-Clause */
#include <sys/param.h>
#include <sys/mman.h>
#include <assert.h>
#include <err.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <nvmm.h>

_Static_assert(sizeof(struct nvmm_ctl_irq_line) == 12, "IRQ_LINE ABI");
_Static_assert(sizeof(struct nvmm_ctl_signal_msi) == 16, "SIGNAL_MSI ABI");

static void
check_device_ctl(nvmm_machid_t machid)
{
	struct nvmm_ctl_irq_line line = { .machid = machid };
	struct nvmm_ctl_signal_msi msi = { .machid = machid };
	struct nvmm_ctl_mach_info info = { .machid = machid };
	struct nvmm_ioc_ctl requests[] = {
		{ NVMM_CTL_IRQ_LINE, &line, sizeof(line) },
		{ NVMM_CTL_SIGNAL_MSI, &msi, sizeof(msi) },
	};
	int other = open("/dev/nvmm", O_RDWR | O_CLOEXEC);

	assert(other >= 0);
	for (size_t i = 0; i < nitems(requests); i++) {
		struct nvmm_ioc_ctl *req = &requests[i];

		assert(nvmm_ctl(req->op, NULL, req->size - 1) == -1 &&
		    errno == EINVAL);
		assert(nvmm_ctl(req->op, NULL, req->size + 1) == -1 &&
		    errno == EINVAL);
		assert(nvmm_ctl(req->op, NULL, req->size) == -1 &&
		    errno == EFAULT);
		assert(ioctl(other, NVMM_IOC_CTL, req) == -1 && errno == EPERM);
	}
	assert(close(other) == 0);
	assert(nvmm_ctl(-1, NULL, 0) == -1 && errno == EINVAL);
	assert(nvmm_ctl(NVMM_CTL_MACH_INFO, &info, sizeof(info)) == 0);
	assert(info.pid == getpid() && info.nvcpus == 0);
}

/* Extend DS so real-mode code can address both APIC pages. */
static void
setup_ds(struct nvmm_machine *mach, struct nvmm_vcpu *cpu)
{
	assert(nvmm_vcpu_getstate(mach, cpu, NVMM_X64_STATE_SEGS) == 0);
	cpu->state->segs[NVMM_X64_SEG_DS].limit = UINT32_MAX;
	cpu->state->segs[NVMM_X64_SEG_DS].attrib.g = 1;
	assert(nvmm_vcpu_setstate(mach, cpu, NVMM_X64_STATE_SEGS) == 0);
}

int
main(void)
{
	const uint8_t code[] = {
		0xb0, 0xfa, 0xe6, 0x21,	/* Set master PIC mask. */
		0xe4, 0x21, 0xe6, 0x80,	/* Read back, exit on port 80. */
		0xfa, 0xf4, 0xe6, 0x80,	/* CLI; HLT; must not reach OUT. */
		0x0f, 0xa2, 0xe6, 0x80,	/* CPUID; OUT */
		0xa1, 0x00, 0x10,	/* MOV AX, [0x1000] */
		/* Real mode, 32-bit operands and addresses. */
		[32] = 0x66, 0x67, 0xa3, 0, 0, 0xc0, 0xfe, /* IOREGSEL */
		0x66, 0x85, 0xdb,	/* TEST EBX, EBX */
		0x74, 0x0a,		/* Skip write when EBX is zero */
		0x66, 0x89, 0xd8,	/* MOV EAX, EBX */
		0x66, 0x67, 0xa3, 0x10, 0, 0xc0, 0xfe, /* Write IOWIN */
		0x66, 0x67, 0xa1, 0x10, 0, 0xc0, 0xfe, /* Read IOWIN */
		0xe6, 0x80,		/* OUT */
		/* Enable the LAPIC, leave IF clear and sample IRR[95:64]. */
		[64] = 0xfa, 0x66, 0xb8, 0xff, 1, 0, 0,
		0x66, 0x67, 0xa3, 0xf0, 0, 0xe0, 0xfe,
		[78] = 0x66, 0x67, 0xa1, 0x20, 2, 0xe0, 0xfe,
		0xe6, 0x80,
		/* REP is ignored on MOV; IOREGSEL is zero after reset. */
		[96] = 0xf3, 0x66, 0x67, 0xa1, 0, 0, 0xc0, 0xfe,
		0xe6, 0x80,
		/* A word read of the same register must fail without commit. */
		[112] = 0x67, 0xa1, 0, 0, 0xc0, 0xfe
	};
	static const struct {
		uint32_t reg, data, expected;
	} ioapic[] = {
		{ 1, 0, 0x170011 },		/* 24 pins, version 0x11 */
		{ 0x3e, 0x14040, 0x10040 },	/* Remote IRR is read-only */
		{ 0x3e, 0, 0x10000 },		/* Reset masks all pins */
	};
	struct nvmm_machine mach;
	struct nvmm_capability cap;
	struct nvmm_vcpu cpu;
	struct nvmm_ctl_irq_line line = { 0 };
	struct nvmm_vcpu_conf_cpuid conf = { 0 };
	uintptr_t mem;
	struct nvmm_ioc_gpa_map map = { 0 };
	unsigned int i;
	int fd;

	alarm(15);
	/* Reserve the next descriptor for libnvmm in this single-threaded test. */
	fd = open("/dev/null", O_RDONLY);
	assert(fd >= 0 && close(fd) == 0);
	assert(nvmm_init() == 0);
	assert(nvmm_capability(&cap) == 0);
	assert(cap.arch.mach_conf_support & NVMM_CAP_ARCH_MACH_CONF_IRQCHIP);
	assert(nvmm_machine_create(&mach) == 0);
	check_device_ctl(mach.machid);
	line.machid = mach.machid;
	assert(nvmm_machine_configure(&mach, NVMM_MACH_CONF_IRQCHIP_RESET,
	    NULL) == -1 && errno == ENOTSUP);
	assert(nvmm_ctl(NVMM_CTL_IRQ_LINE, &line, sizeof(line)) == -1 &&
	    errno == ENOTSUP);
	assert(nvmm_vcpu_create(&mach, 0, &cpu) == 0);
	assert(nvmm_machine_configure(&mach, NVMM_MACH_CONF_IRQCHIP, NULL)
	    == -1 && errno == EBUSY);
	assert(nvmm_vcpu_destroy(&mach, &cpu) == 0);
	mem = (uintptr_t)mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE, -1, 0);
	assert((void *)mem != MAP_FAILED);
	assert(nvmm_hva_map(&mach, mem, PAGE_SIZE) == 0);
	assert(nvmm_gpa_map(&mach, mem, 0xfec00000, PAGE_SIZE, PROT_READ) == 0);
	assert(nvmm_machine_configure(&mach, NVMM_MACH_CONF_IRQCHIP, NULL)
	    == -1 && errno == EBUSY);
	assert(nvmm_gpa_unmap(&mach, mem, 0xfec00000, PAGE_SIZE) == 0);
	assert(nvmm_machine_configure(&mach, NVMM_MACH_CONF_IRQCHIP, NULL) == 0);
	assert(nvmm_machine_configure(&mach, NVMM_MACH_CONF_IRQCHIP, NULL)
	    == -1 && errno == EALREADY);
	/* libnvmm aborts when the GPA_MAP ioctl fails after __area_add. */
	map.machid = mach.machid;
	map.hva = mem;
	map.gpa = 0xfee00000;
	map.size = PAGE_SIZE;
	map.prot = PROT_READ;
	assert(ioctl(fd, NVMM_IOC_GPA_MAP, &map) == -1 && errno == EBUSY);
	assert(nvmm_gpa_map(&mach, mem, 0xffff0000, PAGE_SIZE,
	    PROT_READ | PROT_EXEC) == 0);
	memcpy((void *)mem, code, sizeof(code));
	assert(nvmm_vcpu_create(&mach, 0, &cpu) == 0);
	assert(nvmm_ctl(NVMM_CTL_IRQ_LINE, &line, sizeof(line) - 1) == -1);
	line.level = 2;
	assert(nvmm_ctl(NVMM_CTL_IRQ_LINE, &line, sizeof(line)) == -1);
	line.level = 0;
	line.irq = 2;
	assert(nvmm_ctl(NVMM_CTL_IRQ_LINE, &line, sizeof(line)) == -1);
	assert(nvmm_machine_set_irq_line(&mach, 0, false) == 0);
	assert(nvmm_machine_signal_msi(&mach, 0, 0x41) == -1 && errno == EINVAL);
	assert(nvmm_machine_signal_msi(&mach, 0xfee00000, 0) == -1 &&
	    errno == EINVAL);
	for (i = 0; i < 2; ++i) {
		assert(nvmm_vcpu_getstate(&mach, &cpu, NVMM_X64_STATE_GPRS) == 0);
		cpu.state->gprs[NVMM_X64_GPR_RIP] = i ? 4 : 0;
		assert(nvmm_vcpu_setstate(&mach, &cpu, NVMM_X64_STATE_GPRS) == 0);
		do {
			if (nvmm_vcpu_run(&mach, &cpu) == -1)
				err(1, "run");
		} while (cpu.exit->reason == NVMM_VCPU_EXIT_NONE);
		assert(cpu.exit->reason == NVMM_VCPU_EXIT_IO);
		assert(cpu.exit->u.io.port == 0x80);
		assert(nvmm_vcpu_getstate(&mach, &cpu, NVMM_X64_STATE_GPRS) == 0);
		assert((cpu.state->gprs[NVMM_X64_GPR_RAX] & 255) ==
		    (i ? 0xff : 0xfa));
		cpu.event->type = NVMM_VCPU_EVENT_INTR;
		cpu.event->vector = 2;
		assert(nvmm_vcpu_inject(&mach, &cpu) == 0);
		assert(nvmm_machine_configure(&mach,
		    NVMM_MACH_CONF_IRQCHIP_RESET, NULL) == 0);
		assert(!mach.pages[0]->event_commit);
	}
	setup_ds(&mach, &cpu);
	for (i = 0; i < nitems(ioapic); ++i) {
		assert(nvmm_vcpu_getstate(&mach, &cpu, NVMM_X64_STATE_GPRS) == 0);
		cpu.state->gprs[NVMM_X64_GPR_RIP] = 32;
		cpu.state->gprs[NVMM_X64_GPR_RAX] = ioapic[i].reg;
		cpu.state->gprs[NVMM_X64_GPR_RBX] = ioapic[i].data;
		assert(nvmm_vcpu_setstate(&mach, &cpu, NVMM_X64_STATE_GPRS) == 0);
		do {
			assert(nvmm_vcpu_run(&mach, &cpu) == 0);
		} while (cpu.exit->reason == NVMM_VCPU_EXIT_NONE);
		assert(cpu.exit->reason == NVMM_VCPU_EXIT_IO);
		assert(cpu.exit->u.io.port == 0x80);
		assert(nvmm_vcpu_getstate(&mach, &cpu, NVMM_X64_STATE_GPRS) == 0);
		if (cpu.state->gprs[NVMM_X64_GPR_RAX] != ioapic[i].expected)
			errx(1, "IOAPIC reg %#x: expected %#x, got %#jx",
			    ioapic[i].reg, ioapic[i].expected,
			    (uintmax_t)cpu.state->gprs[NVMM_X64_GPR_RAX]);
		assert(nvmm_machine_configure(&mach,
		    NVMM_MACH_CONF_IRQCHIP_RESET, NULL) == 0);
	}
	assert(nvmm_vcpu_getstate(&mach, &cpu, NVMM_X64_STATE_GPRS) == 0);
	cpu.state->gprs[NVMM_X64_GPR_RIP] = 96;
	cpu.state->gprs[NVMM_X64_GPR_RAX] = 0xabcd;
	cpu.state->gprs[NVMM_X64_GPR_RCX] = 1;
	assert(nvmm_vcpu_setstate(&mach, &cpu, NVMM_X64_STATE_GPRS) == 0);
	do {
		assert(nvmm_vcpu_run(&mach, &cpu) == 0);
	} while (cpu.exit->reason == NVMM_VCPU_EXIT_NONE);
	assert(cpu.exit->reason == NVMM_VCPU_EXIT_IO);
	assert(cpu.exit->u.io.port == 0x80);
	assert(nvmm_vcpu_getstate(&mach, &cpu, NVMM_X64_STATE_GPRS) == 0);
	assert(cpu.state->gprs[NVMM_X64_GPR_RAX] == 0);
	if (cpu.state->gprs[NVMM_X64_GPR_RCX] != 1)
		errx(1, "REP on MOV changed RCX");

	cpu.state->gprs[NVMM_X64_GPR_RIP] = 112;
	cpu.state->gprs[NVMM_X64_GPR_RAX] = 0xabcd;
	assert(nvmm_vcpu_setstate(&mach, &cpu, NVMM_X64_STATE_GPRS) == 0);
	while (nvmm_vcpu_run(&mach, &cpu) == 0)
		assert(cpu.exit->reason == NVMM_VCPU_EXIT_NONE);
	assert(errno == EOPNOTSUPP);
	assert(nvmm_vcpu_getstate(&mach, &cpu, NVMM_X64_STATE_GPRS) == 0);
	assert(cpu.state->gprs[NVMM_X64_GPR_RIP] == 112);
	assert(cpu.state->gprs[NVMM_X64_GPR_RAX] == 0xabcd);

	/* Neither reset nor slot reuse may preserve a pending vector. */
	for (i = 0; i < 4; ++i) {
		if (i == 1 || i == 3)
			assert(nvmm_machine_signal_msi(&mach, 0xfee00000, 0x41) == 0);
		if (i == 2)
			assert(nvmm_machine_configure(&mach,
			    NVMM_MACH_CONF_IRQCHIP_RESET, NULL) == 0);
		if (i == 3) {
			assert(nvmm_vcpu_destroy(&mach, &cpu) == 0);
			assert(nvmm_vcpu_create(&mach, 0, &cpu) == 0);
			setup_ds(&mach, &cpu);
		}
		assert(nvmm_vcpu_getstate(&mach, &cpu, NVMM_X64_STATE_GPRS) == 0);
		cpu.state->gprs[NVMM_X64_GPR_RIP] = i == 1 ? 78 : 64;
		assert(nvmm_vcpu_setstate(&mach, &cpu, NVMM_X64_STATE_GPRS) == 0);
		do {
			assert(nvmm_vcpu_run(&mach, &cpu) == 0);
		} while (cpu.exit->reason == NVMM_VCPU_EXIT_NONE);
		assert(cpu.exit->reason == NVMM_VCPU_EXIT_IO);
		assert(cpu.exit->u.io.port == 0x80);
		assert(nvmm_vcpu_getstate(&mach, &cpu, NVMM_X64_STATE_GPRS) == 0);
		assert(cpu.state->gprs[NVMM_X64_GPR_RAX] == (i == 1 ? 2 : 0));
	}
	conf.leaf = 1;
	conf.mask = 1;
	conf.u.mask.del.edx = 1;
	assert(nvmm_vcpu_configure(&mach, &cpu, NVMM_VCPU_CONF_CPUID, &conf) == 0);
	assert(nvmm_vcpu_getstate(&mach, &cpu, NVMM_X64_STATE_GPRS) == 0);
	cpu.state->gprs[NVMM_X64_GPR_RIP] = 12;
	cpu.state->gprs[NVMM_X64_GPR_RAX] = 1;
	assert(nvmm_vcpu_setstate(&mach, &cpu, NVMM_X64_STATE_GPRS) == 0);
	do {
		assert(nvmm_vcpu_run(&mach, &cpu) == 0);
	} while (cpu.exit->reason == NVMM_VCPU_EXIT_NONE);
	assert(cpu.exit->reason == NVMM_VCPU_EXIT_IO);
	assert(nvmm_vcpu_getstate(&mach, &cpu, NVMM_X64_STATE_GPRS) == 0);
	assert((cpu.state->gprs[NVMM_X64_GPR_RDX] & 1) == 0);
	cpu.state->gprs[NVMM_X64_GPR_RIP] = 16;
	assert(nvmm_vcpu_setstate(&mach, &cpu, NVMM_X64_STATE_GPRS) == 0);
	do {
		assert(nvmm_vcpu_run(&mach, &cpu) == 0);
	} while (cpu.exit->reason == NVMM_VCPU_EXIT_NONE);
	assert(cpu.exit->reason == NVMM_VCPU_EXIT_MEMORY);
	assert(cpu.exit->u.mem.gpa == 0x1000);
	assert(nvmm_vcpu_getstate(&mach, &cpu, NVMM_X64_STATE_GPRS) == 0);
	cpu.state->gprs[NVMM_X64_GPR_RIP] = 8;
	assert(nvmm_vcpu_setstate(&mach, &cpu, NVMM_X64_STATE_GPRS) == 0);
	for (i = 0; i < 3; ++i) {
		assert(nvmm_vcpu_run(&mach, &cpu) == 0);
		assert(cpu.exit->reason == NVMM_VCPU_EXIT_NONE);
	}
	assert(nvmm_vcpu_getstate(&mach, &cpu, NVMM_X64_STATE_GPRS) == 0);
	assert(cpu.state->gprs[NVMM_X64_GPR_RIP] == 10);
	assert(nvmm_machine_configure(&mach,
	    NVMM_MACH_CONF_IRQCHIP_RESET, NULL) == 0);
	assert(nvmm_vcpu_destroy(&mach, &cpu) == 0);
	assert(nvmm_gpa_unmap(&mach, mem, 0xffff0000, PAGE_SIZE) == 0);
	assert(nvmm_hva_unmap(&mach, mem, PAGE_SIZE) == 0);
	assert(nvmm_machine_destroy(&mach) == 0);
	assert(nvmm_machine_create(&mach) == 0);
	assert(nvmm_vcpu_create(&mach, 0, &cpu) == 0);
	/* Reuse the vCPU slot without an IRQchip. CR8 is CPU state only. */
	assert(nvmm_vcpu_getstate(&mach, &cpu, NVMM_X64_STATE_CRS) == 0);
	cpu.state->crs[NVMM_X64_CR_CR8] = 7;
	assert(nvmm_vcpu_setstate(&mach, &cpu, NVMM_X64_STATE_CRS) == 0);
	assert(nvmm_vcpu_getstate(&mach, &cpu, NVMM_X64_STATE_CRS) == 0);
	assert(cpu.state->crs[NVMM_X64_CR_CR8] == 7);
	assert(nvmm_machine_configure(&mach, NVMM_MACH_CONF_IRQCHIP_RESET,
	    NULL) == -1 && errno == ENOTSUP);
	assert(nvmm_machine_destroy(&mach) == 0);
	puts("irqchip: PASS");
	return 0;
}
