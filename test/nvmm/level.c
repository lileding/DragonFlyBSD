/* SPDX-License-Identifier: BSD-2-Clause */
#include <sys/param.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <assert.h>
#include <err.h>
#include <errno.h>
#include <nvmm.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* OUT is the only userspace exit in this real-mode guest. */
static void
expect_port(struct nvmm_machine *mach, struct nvmm_vcpu *cpu, uint16_t port)
{
	do {
		if (nvmm_vcpu_run(mach, cpu) == -1)
			err(1, "run");
	} while (cpu->exit->reason == NVMM_VCPU_EXIT_NONE);
	if (cpu->exit->reason != NVMM_VCPU_EXIT_IO ||
	    cpu->exit->u.io.in || cpu->exit->u.io.port != port)
		errx(1, "expected port %#x, got exit %#jx, port %#x", port,
		    (uintmax_t)cpu->exit->reason, cpu->exit->u.io.port);

	/* Complete the OUT, leaving the guest to execute EOI and IRET. */
	assert(nvmm_vcpu_getstate(mach, cpu, NVMM_X64_STATE_GPRS) == 0);
	cpu->state->gprs[NVMM_X64_GPR_RIP] = cpu->exit->u.io.npc;
	assert(nvmm_vcpu_setstate(mach, cpu, NVMM_X64_STATE_GPRS) == 0);
}

static void
write_reg(struct nvmm_machine *mach, struct nvmm_vcpu *cpu, uint32_t reg,
    uint32_t value)
{
	cpu->state->gprs[NVMM_X64_GPR_RIP] = 0x700;
	cpu->state->gprs[NVMM_X64_GPR_RBX] = reg < PAGE_SIZE ? 0xfee00000 + reg : reg;
	cpu->state->gprs[NVMM_X64_GPR_RAX] = value;
	assert(nvmm_vcpu_setstate(mach, cpu, NVMM_X64_STATE_GPRS) == 0);
	expect_port(mach, cpu, 0x87);
}

/* Contend for the routing token without injecting an extra guest interrupt. */
struct irq_load {
	struct nvmm_machine *mach;
	int stop;
};

static void *
toggle_masked_irq(void *arg)
{
	struct irq_load *load = arg;

	do {
		assert(nvmm_machine_set_irq_line(load->mach, 23, 1) == 0);
		assert(nvmm_machine_set_irq_line(load->mach, 23, 0) == 0);
	} while (!__atomic_load_n(&load->stop, __ATOMIC_ACQUIRE));
	return NULL;
}

struct startup {
	struct nvmm_machine *mach;
	struct nvmm_vcpu *ap;
};

static void *
run_ap(void *arg)
{
	struct startup *s = arg;

	expect_port(s->mach, s->ap, 0x8a);
	return NULL;
}

static void
check_init(struct nvmm_machine *mach, struct nvmm_vcpu *bsp,
    struct nvmm_vcpu *ap, uintptr_t mem)
{
	/* Each SIPI starts once, increments a byte, then spins until stopped. */
	static const uint8_t loop[] = {
		0xfe, 0x06, 0, 9,	/* INC byte [0x900] */
		0x80, 0x3e, 1, 9, 0,	/* CMP byte [0x901], 0 */
		0x74, 0xf9,		/* JE -7 */
		0xe6, 0x8a
	};
	struct startup startup = { mach, ap };
	uint8_t *count = (uint8_t *)(mem + 0x900);
	pthread_t thread;

	memcpy((void *)mem, loop, sizeof(loop));
	assert(pthread_create(&thread, NULL, run_ap, &startup) == 0);
	for (int i = 1; i <= 1000; ++i) {
		write_reg(mach, bsp, 0x300, 0xcc500);
		write_reg(mach, bsp, 0x300, 0xc0600);
		while (__atomic_load_n(count, __ATOMIC_ACQUIRE) != (uint8_t)i)
			sched_yield();
	}
	__atomic_store_n(count + 1, 1, __ATOMIC_RELEASE);
	assert(pthread_join(thread, NULL) == 0);
	puts("1000 concurrent INIT/SIPI: PASS");
}

static uint32_t
read_reg(struct nvmm_machine *mach, struct nvmm_vcpu *cpu, uint32_t reg)
{
	cpu->state->gprs[NVMM_X64_GPR_RIP] = 0x710;
	cpu->state->gprs[NVMM_X64_GPR_RBX] = reg < PAGE_SIZE ? 0xfee00000 + reg : reg;
	assert(nvmm_vcpu_setstate(mach, cpu, NVMM_X64_STATE_GPRS) == 0);
	expect_port(mach, cpu, 0x87);
	return cpu->state->gprs[NVMM_X64_GPR_RAX];
}

static void
check_svr(struct nvmm_machine *mach, struct nvmm_vcpu *cpu)
{
	static const uint32_t lvt[] = {
		0x320, 0x330, 0x340, 0x350, 0x360, 0x370
	};

	/* MaxLVT is the highest supported index, not the entry count. */
	assert(((read_reg(mach, cpu, 0x30) >> 16) & 0xff) == nitems(lvt) - 1);
	for (unsigned int i = 0; i < nitems(lvt); ++i)
		write_reg(mach, cpu, lvt[i], 0x51);
	write_reg(mach, cpu, 0x380, 50000000);
	assert(read_reg(mach, cpu, 0x390) != 0);
	write_reg(mach, cpu, 0xf0, 0xff);
	assert(read_reg(mach, cpu, 0x390) == 0);
	for (unsigned int i = 0; i < nitems(lvt); ++i) {
		assert(read_reg(mach, cpu, lvt[i]) == 0x10051);
		write_reg(mach, cpu, lvt[i], 0x52);
		assert(read_reg(mach, cpu, lvt[i]) == 0x10052);
	}
	/* Re-enable must restart only periodic timers, leaving them masked. */
	write_reg(mach, cpu, 0xf0, 0x1ff);
	for (unsigned int i = 0; i < nitems(lvt); ++i)
		assert(read_reg(mach, cpu, lvt[i]) == 0x10052);
	assert(read_reg(mach, cpu, 0x390) == 0);
	write_reg(mach, cpu, 0x320, 0x52);
	assert(read_reg(mach, cpu, 0x390) == 0);
	write_reg(mach, cpu, 0x3e0, 1);
	assert(read_reg(mach, cpu, 0x390) == 0);
	write_reg(mach, cpu, 0x320, 0x20051);
	write_reg(mach, cpu, 0x380, 50000000);
	write_reg(mach, cpu, 0xf0, 0xff);
	assert(read_reg(mach, cpu, 0x390) == 0);
	assert(read_reg(mach, cpu, 0x380) == 50000000);
	write_reg(mach, cpu, 0xf0, 0x1ff);
	assert(read_reg(mach, cpu, 0x320) == 0x30051);
	assert(read_reg(mach, cpu, 0x390) != 0);
	write_reg(mach, cpu, 0x380, 0);
	puts("SVR/LVT/timer: PASS");
}

static void
create_bsp(struct nvmm_machine *mach, struct nvmm_vcpu *cpu)
{
	assert(nvmm_vcpu_create(mach, 0, cpu) == 0);
	assert(nvmm_vcpu_getstate(mach, cpu,
	    NVMM_X64_STATE_GPRS | NVMM_X64_STATE_SEGS) == 0);
	cpu->state->segs[NVMM_X64_SEG_CS].selector = 0;
	cpu->state->segs[NVMM_X64_SEG_CS].base = 0;
	cpu->state->segs[NVMM_X64_SEG_DS].limit = UINT32_MAX;
	cpu->state->segs[NVMM_X64_SEG_DS].attrib.g = 1;
	cpu->state->segs[NVMM_X64_SEG_ES] = cpu->state->segs[NVMM_X64_SEG_DS];
	assert(nvmm_vcpu_setstate(mach, cpu, NVMM_X64_STATE_SEGS) == 0);
}

static void
check_timer_reset(struct nvmm_machine *mach, struct nvmm_vcpu *cpu)
{
	/* Keep IF clear while a periodic timer races reset and slot reuse. */
	for (int i = 0; i < 100; ++i) {
		write_reg(mach, cpu, 0xf0, 0x1ff);
		write_reg(mach, cpu, 0x320, 0x20051);
		write_reg(mach, cpu, 0x380, 1000);
		usleep(1000);
		if ((i & 1) == 0) {
			assert(nvmm_machine_configure(mach,
			    NVMM_MACH_CONF_IRQCHIP_RESET, NULL) == 0);
		} else {
			assert(nvmm_vcpu_destroy(mach, cpu) == 0);
			create_bsp(mach, cpu);
		}
		write_reg(mach, cpu, 0xf0, 0x1ff);
		assert(read_reg(mach, cpu, 0x390) == 0);
		assert(read_reg(mach, cpu, 0x220) == 0);
	}
	puts("timer reset and reuse: PASS");
}

static void
check_overlap(struct nvmm_machine *mach, struct nvmm_vcpu *cpu)
{
	int avic_enabled;
	size_t len = sizeof(avic_enabled);

	assert(sysctlbyname("hw.vmm.avic_enable", &avic_enabled, &len,
	    NULL, 0) == 0);
	/* Two MSIs coalesce while the previous level ISR is still active. */
	assert(nvmm_machine_set_irq_line(mach, 17, 1) == 0);
	expect_port(mach, cpu, 0x90);
	assert(nvmm_machine_set_irq_line(mach, 17, 0) == 0);
	for (int i = 0; i < 2; ++i)
		assert(nvmm_machine_signal_msi(mach, 0xfee00000, 0x41) == 0);
	expect_port(mach, cpu, 0x91);
	assert(cpu->state->gprs[NVMM_X64_GPR_RAX] == 2);
	expect_port(mach, cpu, 0x90);
	assert(cpu->state->gprs[NVMM_X64_GPR_RAX] == 0);
	expect_port(mach, cpu, 0x91);
	expect_port(mach, cpu, 0x8e);

	/* Now queue a level request while servicing an MSI. */
	assert(nvmm_machine_signal_msi(mach, 0xfee00000, 0x41) == 0);
	expect_port(mach, cpu, 0x90);
	assert(cpu->state->gprs[NVMM_X64_GPR_RAX] == 0);
	assert(nvmm_machine_set_irq_line(mach, 17, 1) == 0);
	expect_port(mach, cpu, 0x91);
	/* AVIC exposes TMR immediately; APICv completes it at vCPU entry. */
	assert(cpu->state->gprs[NVMM_X64_GPR_RAX] == (avic_enabled ? 2 : 0));
	expect_port(mach, cpu, 0x90);
	assert(cpu->state->gprs[NVMM_X64_GPR_RAX] == 2);
	assert(nvmm_machine_set_irq_line(mach, 17, 0) == 0);
	expect_port(mach, cpu, 0x91);
	expect_port(mach, cpu, 0x8f);
	/* A held level and repeated edges may coalesce, but must not stall. */
	assert(nvmm_machine_set_irq_line(mach, 17, 1) == 0);
	for (int i = 0; i < 8; ++i) {
		expect_port(mach, cpu, 0x90);
		assert(cpu->state->gprs[NVMM_X64_GPR_RAX] == 2);
		assert(nvmm_machine_signal_msi(mach, 0xfee00000, 0x41) == 0);
		expect_port(mach, cpu, 0x91);
		assert(cpu->state->gprs[NVMM_X64_GPR_RAX] == 2);
	}
	assert(nvmm_machine_set_irq_line(mach, 17, 0) == 0);
	expect_port(mach, cpu, 0x90);
	assert(cpu->state->gprs[NVMM_X64_GPR_RAX] == 0);
	expect_port(mach, cpu, 0x91);
	expect_port(mach, cpu, 0x93);
	puts("overlapping level/MSI: PASS");
}

/* A nested IRET must not strand a level behind a same-vector MSI. */
static void
check_nested_iret(struct nvmm_machine *mach, struct nvmm_vcpu *cpu,
    uintptr_t mem)
{
	uint8_t *nested = (uint8_t *)(mem + 0x610);
	uint64_t resume;

	*(uint16_t *)(mem + 4 * 0x41) = 0xb00;
	for (int early = 0; early < 2; ++early) {
		*nested = 0;
		assert(nvmm_machine_signal_msi(mach, 0xfee00000, 0x41) == 0);
		expect_port(mach, cpu, 0x94);
		assert(cpu->state->gprs[NVMM_X64_GPR_RAX] == 0);
		assert(nvmm_machine_set_irq_line(mach, 17, 1) == 0);
		if (early)
			assert(nvmm_machine_set_irq_line(mach, 17, 0) == 0);

		/* No OUT between the nested IRET and the outer EOI/IRET. */
		expect_port(mach, cpu, 0x94);
		assert(*nested == 1);
		assert(cpu->state->gprs[NVMM_X64_GPR_RAX] == 2);
		if (!early)
			assert(nvmm_machine_set_irq_line(mach, 17, 0) == 0);
		resume = cpu->state->gprs[NVMM_X64_GPR_RIP];
		assert(read_reg(mach, cpu, 0xfec00010) & 0x4000);
		cpu->state->gprs[NVMM_X64_GPR_RIP] = resume;
		assert(nvmm_vcpu_setstate(mach, cpu, NVMM_X64_STATE_GPRS) == 0);
		expect_port(mach, cpu, 0x95);
		assert(*nested == 2);
		resume = cpu->state->gprs[NVMM_X64_GPR_RIP];
		assert((read_reg(mach, cpu, 0xfec00010) & 0x4000) == 0);
		assert(read_reg(mach, cpu, 0x1a0) == 0);
		cpu->state->gprs[NVMM_X64_GPR_RIP] = resume;
		assert(nvmm_vcpu_setstate(mach, cpu, NVMM_X64_STATE_GPRS) == 0);
		puts(early ? "nested IRET, withdrawn level: PASS" :
		    "nested IRET, held level: PASS");
	}
}

static void
check_recipients(struct nvmm_machine *mach, struct nvmm_vcpu *bsp,
    struct nvmm_vcpu *ap, uintptr_t mem)
{
	const uint32_t select = 0xfec00000, window = 0xfec00010;
	int enabled;
	size_t len = sizeof(enabled);

	/* Only AVIC takes a per-pin snapshot of the logical recipients. */
	if (sysctlbyname("hw.vmm.avic_enable", &enabled, &len, NULL, 0) ||
	    !enabled)
		return;
	assert(nvmm_vcpu_create(mach, 1, ap) == 0);
	write_reg(mach, bsp, 0x300, 0xcc500);
	write_reg(mach, bsp, 0x300, 0xc0600);
	expect_port(mach, ap, 0x8a);
	assert(nvmm_vcpu_getstate(mach, ap, NVMM_X64_STATE_SEGS) == 0);
	ap->state->segs[NVMM_X64_SEG_DS].limit = UINT32_MAX;
	ap->state->segs[NVMM_X64_SEG_DS].attrib.g = 1;
	assert(nvmm_vcpu_setstate(mach, ap, NVMM_X64_STATE_SEGS) == 0);
	write_reg(mach, bsp, 0xd0, 1U << 24);
	write_reg(mach, ap, 0xf0, 0x1ff);
	write_reg(mach, ap, 0xd0, 2U << 24);
	write_reg(mach, bsp, select, 0x33);
	write_reg(mach, bsp, window, 3U << 24);
	write_reg(mach, bsp, select, 0x32);
	write_reg(mach, bsp, window, 0x8841);
	*(uint16_t *)(mem + 4 * 0x41) = 0x500;
	bsp->state->gprs[NVMM_X64_GPR_RSP] = 0xf00;
	ap->state->gprs[NVMM_X64_GPR_RSP] = 0xe00;
	bsp->state->gprs[NVMM_X64_GPR_RIP] = 0x720;
	ap->state->gprs[NVMM_X64_GPR_RIP] = 0x720;
	assert(nvmm_vcpu_setstate(mach, bsp, NVMM_X64_STATE_GPRS) == 0);
	assert(nvmm_vcpu_setstate(mach, ap, NVMM_X64_STATE_GPRS) == 0);
	assert(nvmm_machine_set_irq_line(mach, 17, 1) == 0);
	expect_port(mach, bsp, 0x81);
	expect_port(mach, ap, 0x81);
	expect_port(mach, bsp, 0x92);
	assert(read_reg(mach, bsp, window) & 0x4000);
	bsp->state->gprs[NVMM_X64_GPR_RIP] = 0x726;
	assert(nvmm_vcpu_setstate(mach, bsp, NVMM_X64_STATE_GPRS) == 0);
	/* The last EOI must reassert the held pin on both targets. */
	expect_port(mach, ap, 0x81);
	expect_port(mach, bsp, 0x81);
	assert(nvmm_machine_set_irq_line(mach, 17, 0) == 0);
	expect_port(mach, ap, 0x92);
	expect_port(mach, bsp, 0x87);
	assert((read_reg(mach, bsp, window) & 0x4000) == 0);

	/* Reuse the vector for two independent pins on different CPUs. */
	write_reg(mach, bsp, select, 0x33);
	write_reg(mach, bsp, window, 1U << 24);
	write_reg(mach, bsp, select, 0x35);
	write_reg(mach, bsp, window, 2U << 24);
	write_reg(mach, bsp, select, 0x34);
	write_reg(mach, bsp, window, 0x8841);
	assert(nvmm_machine_set_irq_line(mach, 17, 1) == 0);
	bsp->state->gprs[NVMM_X64_GPR_RIP] = 0x726;
	assert(nvmm_vcpu_setstate(mach, bsp, NVMM_X64_STATE_GPRS) == 0);
	assert(nvmm_machine_set_irq_line(mach, 18, 1) == 0);
	expect_port(mach, bsp, 0x81);
	expect_port(mach, ap, 0x81);
	assert(nvmm_machine_set_irq_line(mach, 17, 0) == 0);
	assert(nvmm_machine_set_irq_line(mach, 18, 0) == 0);
	expect_port(mach, bsp, 0x87);
	assert(read_reg(mach, bsp, window) & 0x4000);
	write_reg(mach, bsp, select, 0x32);
	assert((read_reg(mach, bsp, window) & 0x4000) == 0);

	/* The AP still owes an EOI. Scanning it must not consume BSP HLT. */
	bsp->state->gprs[NVMM_X64_GPR_RIP] = 0x730;
	assert(nvmm_vcpu_setstate(mach, bsp, NVMM_X64_STATE_GPRS) == 0);
	do {
		assert(nvmm_vcpu_run(mach, bsp) == 0);
		assert(bsp->exit->reason == NVMM_VCPU_EXIT_NONE);
		assert(nvmm_vcpu_getstate(mach, bsp, NVMM_X64_STATE_GPRS) == 0);
	} while (bsp->state->gprs[NVMM_X64_GPR_RIP] != 0x732);
	assert(nvmm_machine_signal_msi(mach, 0xfee00000, 0x41) == 0);
	expect_port(mach, bsp, 0x81);
	expect_port(mach, bsp, 0x87);
	puts("HLT with outstanding EOI: PASS");
	expect_port(mach, ap, 0x92);
	write_reg(mach, bsp, select, 0x34);
	assert((read_reg(mach, bsp, window) & 0x4000) == 0);
	assert(nvmm_vcpu_destroy(mach, ap) == 0);
	puts("AVIC logical recipients and shared vector: PASS");
}

int
main(void)
{
	static const uint8_t code[] = {
		/* SIPI vector zero: distinguish startup from resuming the AP. */
		0xe6, 0x88, 0xe6, 0x89,
		[4 * 0x31] = 0, 8, 0, 0,
		[4 * 0x41] = 0, 5, 0, 0,	/* IVT: vector 0x41 -> 0000:0500 */
		[4 * 0x60] = 0, 0xc, 0, 0,
		[0x400] = 0xfa,			/* CLI */
		0x66, 0xb8, 0xff, 1, 0, 0,
		0x66, 0x67, 0xa3, 0xf0, 0, 0xe0, 0xfe, /* Enable LAPIC */
		0x66, 0xb8, 0, 0, 1, 0,
		0x66, 0x67, 0xa3, 0x50, 3, 0xe0, 0xfe, /* Mask LINT0 */
		0x66, 0xb8, 0x32, 0, 0, 0,
		0x66, 0x67, 0xa3, 0, 0, 0xc0, 0xfe, /* Select pin 17 */
		0x66, 0xb8, 0x41, 0x80, 0, 0,
		0x66, 0x67, 0xa3, 0x10, 0, 0xc0, 0xfe, /* Level, vector 0x41 */
		0x66, 0x67, 0xa1, 0x90, 3, 0xe0, 0xfe, /* Read stopped timer */
		0xe6, 0x80,			/* Ready for assertion */
		0xfb, 0x90,			/* STI; NOP */
		0xe6, 0x82,			/* Resumed after IRET */
		0xe6, 0x85,			/* Resumed after MSI */
		0x66, 0xb8, 0x51, 0, 0, 0,
		0x66, 0x67, 0xa3, 0x80, 0, 0xe0, 0xfe, /* Write TPR */
		0xe6, 0x83,
		0x66, 0x67, 0xa1, 0x80, 0, 0xe0, 0xfe, /* Read back TPR */
		0xe6, 0x86,
		0x66, 0x67, 0xa1, 0x80, 0, 0xe0, 0xfe, /* Read TPR */
		0xe6, 0x84,
		0xe6, 0x8d, 0xe6, 0x8e, 0xe6, 0x8f, 0xe6, 0x93,
		0xe6, 0x95, 0xe6, 0x95,
		/* Copy a dword from RAM to IOREGSEL, then back to RAM. */
		0x66, 0xbe, 0, 6, 0, 0,
		0x66, 0xbf, 0, 0, 0xc0, 0xfe,
		0x66, 0x67, 0xa5,
		0x66, 0xbe, 0, 0, 0xc0, 0xfe,
		0x66, 0xbf, 4, 6, 0, 0,
		0x66, 0x67, 0xa5,
		0xe6, 0x87,
		0x66, 0x67, 0xa5,		/* Invalid source: IOREGSEL + 4 */
		/* Vector 0x41 is bit 1 of TMR[95:64]. Sample it before EOI. */
		[0x500] = 0x66, 0x67, 0xa1, 0xa0, 1, 0xe0, 0xfe,
		0xe6, 0x81,
		0x66, 0x31, 0xc0,
		0x66, 0x67, 0xa3, 0xb0, 0, 0xe0, 0xfe, /* EOI */
		0xcf,				/* IRET */
		[0x800] = 0xe6, 0x8b, 0xfb, 0x90, /* OUT; STI; NOP */
		0x66, 0x67, 0xa1, 0x10, 1, 0xe0, 0xfe, /* ISR[63:32] */
		0xe6, 0x8c,
		0x66, 0x31, 0xc0,
		0x66, 0x67, 0xa3, 0xb0, 0, 0xe0, 0xfe, 0xcf,
		/* Sample TMR on entry and once more before EOI. */
		[0xa00] = 0x66, 0x67, 0xa1, 0xa0, 1, 0xe0, 0xfe,
		0xe6, 0x90,
		0x66, 0x67, 0xa1, 0xa0, 1, 0xe0, 0xfe,
		0xe6, 0x91,
		0x66, 0x31, 0xc0,
		0x66, 0x67, 0xa3, 0xb0, 0, 0xe0, 0xfe, 0xcf,
		/* Read TMR, OUT, INT 0x60, EOI, IRET. */
		[0xb00] = 0x66, 0x67, 0xa1, 0xa0, 1, 0xe0, 0xfe,
		0xe6, 0x94, 0xcd, 0x60, 0x66, 0x31, 0xc0,
		0x66, 0x67, 0xa3, 0xb0, 0, 0xe0, 0xfe, 0xcf,
		[0xc00] = 0xfe, 0x06, 0x10, 6, 0xcf, /* INC byte [0x610]; IRET */
		[0x600] = 0x12,
		/* MOV [EBX], EAX or MOV EAX, [EBX]; OUT */
		[0x700] = 0x66, 0x67, 0x89, 0x03, 0xe6, 0x87,
		[0x710] = 0x66, 0x67, 0x8b, 0x03, 0xe6, 0x87,
		[0x720] = 0xfb, 0x90, 0xe6, 0x92, 0xe6, 0x92,
			0xe6, 0x87,
		[0x730] = 0xfb, 0xf4, 0xe6, 0x87	/* STI; HLT; OUT */
	};
	struct nvmm_machine mach;
	struct nvmm_vcpu cpu, ap;
	struct irq_load load = { .mach = &mach };
	pthread_t irq_thread;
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
	create_bsp(&mach, &cpu);
	assert(pthread_create(&irq_thread, NULL, toggle_masked_irq, &load) == 0);
	cpu.state->gprs[NVMM_X64_GPR_RIP] = 0x400;
	cpu.state->gprs[NVMM_X64_GPR_RSP] = 0xf00;
	assert(nvmm_vcpu_setstate(&mach, &cpu, NVMM_X64_STATE_GPRS) == 0);

	expect_port(&mach, &cpu, 0x80);
	assert(cpu.state->gprs[NVMM_X64_GPR_RAX] == 0);
	assert(nvmm_machine_set_irq_line(&mach, 17, 1) == 0);
	expect_port(&mach, &cpu, 0x81);
	assert(cpu.state->gprs[NVMM_X64_GPR_RAX] == 2);
	/* A held line must fire again after EOI, then stop on deassert. */
	expect_port(&mach, &cpu, 0x81);
	assert(cpu.state->gprs[NVMM_X64_GPR_RAX] == 2);
	assert(nvmm_machine_set_irq_line(&mach, 17, 0) == 0);
	expect_port(&mach, &cpu, 0x82);

	/* Reuse the vector for an edge: TMR must not retain the level bit. */
	assert(nvmm_machine_signal_msi(&mach, 0xfee00000, 0x41) == 0);
	expect_port(&mach, &cpu, 0x81);
	assert(cpu.state->gprs[NVMM_X64_GPR_RAX] == 0);
	expect_port(&mach, &cpu, 0x85);

	/* CR8 aliases the priority class of the LAPIC TPR. */
	expect_port(&mach, &cpu, 0x83);
	assert(cpu.exit->exitstate.cr8 == 5);
	assert(nvmm_vcpu_getstate(&mach, &cpu, NVMM_X64_STATE_CRS) == 0);
	assert(cpu.state->crs[NVMM_X64_CR_CR8] == 5);
	expect_port(&mach, &cpu, 0x86);
	assert(cpu.state->gprs[NVMM_X64_GPR_RAX] == 0x51);
	cpu.state->crs[NVMM_X64_CR_CR8] = 3;
	assert(nvmm_vcpu_setstate(&mach, &cpu, NVMM_X64_STATE_CRS) == 0);
	expect_port(&mach, &cpu, 0x84);
	assert(cpu.state->gprs[NVMM_X64_GPR_RAX] == 0x30);
	puts("CR8/TPR: PASS");
	cpu.state->crs[NVMM_X64_CR_CR8] = 0;
	assert(nvmm_vcpu_setstate(&mach, &cpu, NVMM_X64_STATE_CRS) == 0);
	/* Nest the level vector above a lower priority MSI. */
	assert(nvmm_machine_signal_msi(&mach, 0xfee00000, 0x31) == 0);
	expect_port(&mach, &cpu, 0x8b);
	assert(nvmm_machine_set_irq_line(&mach, 17, 1) == 0);
	expect_port(&mach, &cpu, 0x81);
	assert(nvmm_machine_set_irq_line(&mach, 17, 0) == 0);
	expect_port(&mach, &cpu, 0x8c);
	assert(cpu.state->gprs[NVMM_X64_GPR_RAX] == (1U << 17));
	expect_port(&mach, &cpu, 0x8d);
	puts("nested level EOI: PASS");
	*(uint16_t *)(mem + 4 * 0x41) = 0xa00;
	check_overlap(&mach, &cpu);
	check_nested_iret(&mach, &cpu, mem);
	expect_port(&mach, &cpu, 0x87);
	assert(cpu.state->gprs[NVMM_X64_GPR_RSI] == 0xfec00004);
	assert(cpu.state->gprs[NVMM_X64_GPR_RDI] == 0x608);
	assert(*(uint32_t *)(mem + 0x604) == 0x12);
	/* A failed source read must not advance indexes or write to RAM. */
	*(uint32_t *)(mem + 0x608) = 0x12345678;
	while (nvmm_vcpu_run(&mach, &cpu) == 0)
		assert(cpu.exit->reason == NVMM_VCPU_EXIT_NONE);
	assert(errno == EOPNOTSUPP);
	assert(nvmm_vcpu_getstate(&mach, &cpu, NVMM_X64_STATE_GPRS) == 0);
	assert(cpu.state->gprs[NVMM_X64_GPR_RSI] == 0xfec00004);
	assert(cpu.state->gprs[NVMM_X64_GPR_RDI] == 0x608);
	assert(*(uint32_t *)(mem + 0x608) == 0x12345678);
	puts("MOVS RAM/IOAPIC: PASS");

	/* Only INIT assert resets a running AP. A second SIPI alone is ignored. */
	assert(nvmm_vcpu_create(&mach, 1, &ap) == 0);
	for (int i = 0; i < 3; ++i) {
		/* Send level INIT and SIPI to all but self. */
		write_reg(&mach, &cpu, 0x300, i == 1 ? 0xc8500 : 0xcc500);
		write_reg(&mach, &cpu, 0x300, 0xc0600);
		expect_port(&mach, &ap, i == 1 ? 0x89 : 0x88);
	}
	/* An AP INIT must drain the old periodic timer before SIPI. */
	for (int i = 0; i < 100; ++i) {
		assert(nvmm_vcpu_getstate(&mach, &ap, NVMM_X64_STATE_SEGS) == 0);
		ap.state->segs[NVMM_X64_SEG_DS].limit = UINT32_MAX;
		ap.state->segs[NVMM_X64_SEG_DS].attrib.g = 1;
		assert(nvmm_vcpu_setstate(&mach, &ap, NVMM_X64_STATE_SEGS) == 0);
		write_reg(&mach, &ap, 0xf0, 0x1ff);
		assert(read_reg(&mach, &ap, 0x390) == 0);
		assert(read_reg(&mach, &ap, 0x220) == 0);
		write_reg(&mach, &ap, 0x320, 0x20051);
		write_reg(&mach, &ap, 0x380, 1000);
		usleep(1000);
		write_reg(&mach, &cpu, 0x300, 0xcc500);
		write_reg(&mach, &cpu, 0x300, 0xc0600);
		expect_port(&mach, &ap, 0x88);
	}
	puts("AP timer INIT: PASS");
	check_init(&mach, &cpu, &ap, mem);
	__atomic_store_n(&load.stop, 1, __ATOMIC_RELEASE);
	assert(pthread_join(irq_thread, NULL) == 0);
	assert(nvmm_vcpu_destroy(&mach, &ap) == 0);
	puts("INIT deassert: PASS");
	check_svr(&mach, &cpu);
	cpu.state->gprs[NVMM_X64_GPR_RFLAGS] = 2;
	check_timer_reset(&mach, &cpu);
	check_recipients(&mach, &cpu, &ap, mem);
	assert(nvmm_vcpu_destroy(&mach, &cpu) == 0);
	assert(nvmm_gpa_unmap(&mach, mem, 0, PAGE_SIZE) == 0);
	assert(nvmm_hva_unmap(&mach, mem, PAGE_SIZE) == 0);
	assert(nvmm_machine_destroy(&mach) == 0);
	puts("level EOI: PASS");
	return 0;
}
