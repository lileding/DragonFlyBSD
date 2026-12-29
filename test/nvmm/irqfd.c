/* SPDX-License-Identifier: BSD-2-Clause */
#include <sys/param.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <assert.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <nvmm.h>

_Static_assert(sizeof(struct nvmm_ctl_irq) == 24, "IRQFD ABI");
_Static_assert(__builtin_offsetof(struct nvmm_ctl_irq, address) == 8, "address");
_Static_assert(__builtin_offsetof(struct nvmm_ctl_irq, data) == 16, "data");

static void
signal_irq(int fd)
{
	uint64_t value = 1;

	assert(write(fd, &value, sizeof(value)) == sizeof(value));
}

static void
expect_count(int fd, uint64_t expected)
{
	uint64_t value;

	if (expected == 0)
		assert(read(fd, &value, sizeof(value)) == -1 && errno == EAGAIN);
	else
		assert(read(fd, &value, sizeof(value)) == sizeof(value) &&
		    value == expected);
}

/* With IF clear, read IRR bits 64..95 without accepting the interrupt. */
static void
expect_irr(struct nvmm_machine *mach, struct nvmm_vcpu *cpu, uint32_t expected)
{
	assert(nvmm_vcpu_getstate(mach, cpu, NVMM_X64_STATE_GPRS) == 0);
	cpu->state->gprs[NVMM_X64_GPR_RIP] = 0;
	assert(nvmm_vcpu_setstate(mach, cpu, NVMM_X64_STATE_GPRS) == 0);
	do {
		if (nvmm_vcpu_run(mach, cpu) < 0)
			err(1, "run");
	} while (cpu->exit->reason == NVMM_VCPU_EXIT_NONE);
	if (cpu->exit->reason == NVMM_VCPU_EXIT_MEMORY)
		errx(1, "unexpected GPA %#jx", (uintmax_t)cpu->exit->u.mem.gpa);
	if (cpu->exit->reason != NVMM_VCPU_EXIT_IO || cpu->exit->u.io.port != 0x80)
		errx(1, "unexpected exit %#jx", (uintmax_t)cpu->exit->reason);
	assert(nvmm_vcpu_getstate(mach, cpu, NVMM_X64_STATE_GPRS) == 0);
	uint32_t actual = cpu->state->gprs[NVMM_X64_GPR_RAX];
	if (actual != expected)
		errx(1, "IRR: got %#x, expected %#x", actual, expected);
}

static void *
writer(void *arg)
{
	int fd = *(int *)arg;

	for (int i = 0; i < 20000; ++i)
		signal_irq(fd);
	return NULL;
}

int
main(void)
{
	const uint8_t code[] = {
		0xfa,					/* CLI */
		0x66, 0xb8, 0xff, 1, 0, 0,		/* Enable LAPIC */
		0x66, 0x67, 0xa3, 0xf0, 0, 0xe0, 0xfe,	/* Write SVR */
		0x66, 0xb8, 0, 0, 1, 0,		/* Mask ExtINT (IF is clear) */
		0x66, 0x67, 0xa3, 0x50, 3, 0xe0, 0xfe,	/* Write LINT0 */
		0x66, 0x67, 0xa1, 0x20, 2, 0xe0, 0xfe,	/* Read IRR2 */
		0xe6, 0x80				/* OUT */
	};
	struct nvmm_capability cap;
	struct nvmm_machine mach, other;
	struct nvmm_vcpu cpu;
	struct nvmm_ctl_notify notify;
	struct nvmm_ctl_irq irq = { .address = 0xfee00000, .data = 0x41 };
	struct nvmm_ctl_ioevent doorbell = { .address = 0xf0000000, .width = 4 };
	struct nvmm_ioc_ctl ctl = {
		.op = NVMM_CTL_NOTIFY_CREATE, .data = &notify, .size = sizeof(notify)
	};
	pthread_t thread;
	uintptr_t mem;
	int owner, fd;

	alarm(30);
	assert(nvmm_init() == 0 && nvmm_capability(&cap) == 0);
	assert(cap.arch.mach_conf_support & NVMM_CAP_ARCH_MACH_CONF_IRQFD);
	assert(nvmm_machine_create(&mach) == 0);
	irq.machid = doorbell.machid = mach.machid;
	assert(nvmm_ctl(NVMM_CTL_NOTIFY_CREATE, &notify, sizeof(notify)) == 0);
	irq.fd = doorbell.fd = notify.fd;
	assert(nvmm_ctl(NVMM_CTL_IRQ_BIND, &irq, sizeof(irq)) < 0 &&
	    errno == ENOTSUP);
	assert(nvmm_machine_configure(&mach, NVMM_MACH_CONF_IRQCHIP, NULL) == 0);
	assert(nvmm_ctl(NVMM_CTL_IRQ_BIND, &irq, sizeof(irq) - 1) < 0 &&
	    errno == EINVAL);
	assert(nvmm_ctl(NVMM_CTL_IRQ_UNBIND, &irq, sizeof(irq)) < 0 &&
	    errno == ENOENT);
	owner = open("/dev/nvmm", O_RDONLY | O_CLOEXEC);
	assert(owner >= 0);
	irq.fd = owner;
	assert(nvmm_ctl(NVMM_CTL_IRQ_BIND, &irq, sizeof(irq)) < 0 &&
	    errno == EBADF);
	assert(ioctl(owner, NVMM_IOC_CTL, &ctl) == 0);
	irq.fd = notify.fd;
	assert(nvmm_ctl(NVMM_CTL_IRQ_BIND, &irq, sizeof(irq)) < 0 &&
	    errno == EPERM);
	assert(close(owner) == 0 && close(irq.fd) == 0);
	irq.fd = doorbell.fd;
	assert(nvmm_ctl(NVMM_CTL_IOEVENT_BIND, &doorbell, sizeof(doorbell)) == 0);
	assert(nvmm_ctl(NVMM_CTL_IRQ_BIND, &irq, sizeof(irq)) < 0 && errno == EBUSY);
	assert(nvmm_ctl(NVMM_CTL_IOEVENT_UNBIND, &doorbell, sizeof(doorbell)) == 0);

	mem = (uintptr_t)mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE, -1, 0);
	assert((void *)mem != MAP_FAILED);
	assert(nvmm_hva_map(&mach, mem, PAGE_SIZE) == 0);
	assert(nvmm_gpa_map(&mach, mem, 0xffff0000, PAGE_SIZE,
	    PROT_READ | PROT_EXEC) == 0);
	memcpy((void *)mem, code, sizeof(code));
	assert(nvmm_vcpu_create(&mach, 0, &cpu) == 0);
	/* Extend DS for real-mode access to the LAPIC page. */
	assert(nvmm_vcpu_getstate(&mach, &cpu, NVMM_X64_STATE_SEGS) == 0);
	cpu.state->segs[NVMM_X64_SEG_DS].limit = UINT32_MAX;
	cpu.state->segs[NVMM_X64_SEG_DS].attrib.g = 1;
	assert(nvmm_vcpu_setstate(&mach, &cpu, NVMM_X64_STATE_SEGS) == 0);
	expect_irr(&mach, &cpu, 0);

	/* Masked completions coalesce. Binding replays them exactly once. */
	signal_irq(irq.fd);
	signal_irq(irq.fd);
	irq.address = 0;
	assert(nvmm_ctl(NVMM_CTL_IRQ_BIND, &irq, sizeof(irq)) < 0);
	irq.address = 0xfee01000;	/* No vCPU 1: replay must not lose count. */
	assert(nvmm_ctl(NVMM_CTL_IRQ_BIND, &irq, sizeof(irq)) < 0 && errno == ENOENT);
	expect_count(irq.fd, 2);
	signal_irq(irq.fd);
	signal_irq(irq.fd);
	irq.address = 0xfee00000;
	assert(nvmm_ctl(NVMM_CTL_IRQ_BIND, &irq, sizeof(irq)) == 0);
	expect_count(irq.fd, 0);
	expect_irr(&mach, &cpu, 2);
	assert(nvmm_ctl(NVMM_CTL_IOEVENT_BIND, &doorbell, sizeof(doorbell)) < 0 &&
	    errno == EBUSY);
	assert(nvmm_machine_create(&other) == 0);
	assert(nvmm_machine_configure(&other, NVMM_MACH_CONF_IRQCHIP, NULL) == 0);
	irq.machid = other.machid;
	assert(nvmm_ctl(NVMM_CTL_IRQ_BIND, &irq, sizeof(irq)) < 0 && errno == EBUSY);
	assert(nvmm_machine_destroy(&other) == 0);
	irq.machid = mach.machid;
	irq.data = 0x42;
	assert(nvmm_ctl(NVMM_CTL_IRQ_BIND, &irq, sizeof(irq)) == 0);
	expect_irr(&mach, &cpu, 2);
	irq.data = 0x10;
	assert(nvmm_ctl(NVMM_CTL_IRQ_BIND, &irq, sizeof(irq)) < 0);
	irq.data = 0x42;
	fd = dup(irq.fd);
	assert(fd >= 0 && close(irq.fd) == 0);
	irq.fd = fd;
	signal_irq(fd);
	expect_irr(&mach, &cpu, 6);
	expect_count(fd, 0);
	assert(nvmm_ctl(NVMM_CTL_IRQ_UNBIND, &irq, sizeof(irq)) == 0);
	signal_irq(fd);
	expect_count(fd, 1);
	signal_irq(fd);
	irq.data = 0x43;
	assert(nvmm_ctl(NVMM_CTL_IRQ_BIND, &irq, sizeof(irq)) == 0);
	expect_irr(&mach, &cpu, 14);

	/* Closing another fd sharing this vector must not revoke our route. */
	assert(nvmm_ctl(NVMM_CTL_NOTIFY_CREATE, &notify, sizeof(notify)) == 0);
	irq.fd = notify.fd;
	assert(nvmm_ctl(NVMM_CTL_IRQ_BIND, &irq, sizeof(irq)) == 0);
	assert(close(irq.fd) == 0);
	irq.fd = fd;
	assert(nvmm_machine_configure(&mach, NVMM_MACH_CONF_IRQCHIP_RESET, NULL) == 0);
	expect_irr(&mach, &cpu, 0);
	signal_irq(fd);
	expect_irr(&mach, &cpu, 8);
	expect_count(fd, 0);

	assert(pthread_create(&thread, NULL, writer, &fd) == 0);
	for (int i = 0; i < 500; ++i) {
		irq.data = 0x44 + (i & 1);
		assert(nvmm_ctl(NVMM_CTL_IRQ_BIND, &irq, sizeof(irq)) == 0);
		assert(nvmm_ctl(NVMM_CTL_IRQ_UNBIND, &irq, sizeof(irq)) == 0);
	}
	assert(nvmm_ctl(NVMM_CTL_IRQ_BIND, &irq, sizeof(irq)) == 0);
	assert(nvmm_machine_destroy(&mach) == 0);
	assert(pthread_join(thread, NULL) == 0);
	assert(nvmm_machine_create(&mach) == 0);
	assert(nvmm_machine_configure(&mach, NVMM_MACH_CONF_IRQCHIP, NULL) == 0);
	uint64_t count;
	ssize_t n = read(fd, &count, sizeof(count));
	assert(n == sizeof(count) || (n < 0 && errno == EAGAIN));
	signal_irq(fd);
	expect_count(fd, 1);
	assert(close(fd) == 0 && nvmm_machine_destroy(&mach) == 0);
	puts("irqfd: PASS");
	return 0;
}
