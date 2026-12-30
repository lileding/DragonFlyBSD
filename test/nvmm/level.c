/* SPDX-License-Identifier: BSD-2-Clause */
#include <sys/param.h>
#include <sys/mman.h>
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
write_lapic(struct nvmm_machine *mach, struct nvmm_vcpu *cpu, uint32_t reg,
    uint32_t value)
{
	cpu->state->gprs[NVMM_X64_GPR_RIP] = 0x700;
	cpu->state->gprs[NVMM_X64_GPR_RBX] = 0xfee00000 + reg;
	cpu->state->gprs[NVMM_X64_GPR_RAX] = value;
	assert(nvmm_vcpu_setstate(mach, cpu, NVMM_X64_STATE_GPRS) == 0);
	expect_port(mach, cpu, 0x87);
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
		write_lapic(mach, bsp, 0x300, 0xcc500);
		write_lapic(mach, bsp, 0x300, 0xc0600);
		while (__atomic_load_n(count, __ATOMIC_ACQUIRE) != (uint8_t)i)
			sched_yield();
	}
	__atomic_store_n(count + 1, 1, __ATOMIC_RELEASE);
	assert(pthread_join(thread, NULL) == 0);
	puts("1000 concurrent INIT/SIPI: PASS");
}

static uint32_t
read_lapic(struct nvmm_machine *mach, struct nvmm_vcpu *cpu, uint32_t reg)
{
	cpu->state->gprs[NVMM_X64_GPR_RIP] = 0x710;
	cpu->state->gprs[NVMM_X64_GPR_RBX] = 0xfee00000 + reg;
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
	assert(((read_lapic(mach, cpu, 0x30) >> 16) & 0xff) == nitems(lvt) - 1);
	for (unsigned int i = 0; i < nitems(lvt); ++i)
		write_lapic(mach, cpu, lvt[i], 0x51);
	write_lapic(mach, cpu, 0x380, 50000000);
	assert(read_lapic(mach, cpu, 0x390) != 0);
	write_lapic(mach, cpu, 0xf0, 0xff);
	assert(read_lapic(mach, cpu, 0x390) == 0);
	for (unsigned int i = 0; i < nitems(lvt); ++i) {
		assert(read_lapic(mach, cpu, lvt[i]) == 0x10051);
		write_lapic(mach, cpu, lvt[i], 0x52);
		assert(read_lapic(mach, cpu, lvt[i]) == 0x10052);
	}
	/* Re-enable must restart only periodic timers, leaving them masked. */
	write_lapic(mach, cpu, 0xf0, 0x1ff);
	for (unsigned int i = 0; i < nitems(lvt); ++i)
		assert(read_lapic(mach, cpu, lvt[i]) == 0x10052);
	assert(read_lapic(mach, cpu, 0x390) == 0);
	write_lapic(mach, cpu, 0x320, 0x52);
	assert(read_lapic(mach, cpu, 0x390) == 0);
	write_lapic(mach, cpu, 0x3e0, 1);
	assert(read_lapic(mach, cpu, 0x390) == 0);
	write_lapic(mach, cpu, 0x320, 0x20051);
	write_lapic(mach, cpu, 0x380, 50000000);
	write_lapic(mach, cpu, 0xf0, 0xff);
	assert(read_lapic(mach, cpu, 0x390) == 0);
	assert(read_lapic(mach, cpu, 0x380) == 50000000);
	write_lapic(mach, cpu, 0xf0, 0x1ff);
	assert(read_lapic(mach, cpu, 0x320) == 0x30051);
	assert(read_lapic(mach, cpu, 0x390) != 0);
	write_lapic(mach, cpu, 0x380, 0);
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
		write_lapic(mach, cpu, 0xf0, 0x1ff);
		write_lapic(mach, cpu, 0x320, 0x20051);
		write_lapic(mach, cpu, 0x380, 1000);
		usleep(1000);
		if ((i & 1) == 0) {
			assert(nvmm_machine_configure(mach,
			    NVMM_MACH_CONF_IRQCHIP_RESET, NULL) == 0);
		} else {
			assert(nvmm_vcpu_destroy(mach, cpu) == 0);
			create_bsp(mach, cpu);
		}
		write_lapic(mach, cpu, 0xf0, 0x1ff);
		assert(read_lapic(mach, cpu, 0x390) == 0);
		assert(read_lapic(mach, cpu, 0x220) == 0);
	}
	puts("timer reset and reuse: PASS");
}

static void
check_overlap(struct nvmm_machine *mach, struct nvmm_vcpu *cpu)
{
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
	assert(cpu->state->gprs[NVMM_X64_GPR_RAX] == 0);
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

int
main(void)
{
	static const uint8_t code[] = {
		/* SIPI vector zero: distinguish startup from resuming the AP. */
		0xe6, 0x88, 0xe6, 0x89,
		[4 * 0x31] = 0, 8, 0, 0,
		[4 * 0x41] = 0, 5, 0, 0,	/* IVT: vector 0x41 -> 0000:0500 */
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
		0xe6, 0x8d, 0xe6, 0x8e, 0xe6, 0x8f, 0xe6, 0x93,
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
		[0x600] = 0x12,
		/* MOV [EBX], EAX or MOV EAX, [EBX]; OUT */
		[0x700] = 0x66, 0x67, 0x89, 0x03, 0xe6, 0x87,
		[0x710] = 0x66, 0x67, 0x8b, 0x03, 0xe6, 0x87
	};
	struct nvmm_machine mach;
	struct nvmm_vcpu cpu, ap;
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
		write_lapic(&mach, &cpu, 0x300, i == 1 ? 0xc8500 : 0xcc500);
		write_lapic(&mach, &cpu, 0x300, 0xc0600);
		expect_port(&mach, &ap, i == 1 ? 0x89 : 0x88);
	}
	/* An AP INIT must drain the old periodic timer before SIPI. */
	for (int i = 0; i < 100; ++i) {
		assert(nvmm_vcpu_getstate(&mach, &ap, NVMM_X64_STATE_SEGS) == 0);
		ap.state->segs[NVMM_X64_SEG_DS].limit = UINT32_MAX;
		ap.state->segs[NVMM_X64_SEG_DS].attrib.g = 1;
		assert(nvmm_vcpu_setstate(&mach, &ap, NVMM_X64_STATE_SEGS) == 0);
		write_lapic(&mach, &ap, 0xf0, 0x1ff);
		assert(read_lapic(&mach, &ap, 0x390) == 0);
		assert(read_lapic(&mach, &ap, 0x220) == 0);
		write_lapic(&mach, &ap, 0x320, 0x20051);
		write_lapic(&mach, &ap, 0x380, 1000);
		usleep(1000);
		write_lapic(&mach, &cpu, 0x300, 0xcc500);
		write_lapic(&mach, &cpu, 0x300, 0xc0600);
		expect_port(&mach, &ap, 0x88);
	}
	puts("AP timer INIT: PASS");
	check_init(&mach, &cpu, &ap, mem);
	assert(nvmm_vcpu_destroy(&mach, &ap) == 0);
	puts("INIT deassert: PASS");
	check_svr(&mach, &cpu);
	cpu.state->gprs[NVMM_X64_GPR_RFLAGS] = 2;
	check_timer_reset(&mach, &cpu);
	assert(nvmm_vcpu_destroy(&mach, &cpu) == 0);
	assert(nvmm_gpa_unmap(&mach, mem, 0, PAGE_SIZE) == 0);
	assert(nvmm_hva_unmap(&mach, mem, PAGE_SIZE) == 0);
	assert(nvmm_machine_destroy(&mach) == 0);
	puts("level EOI: PASS");
	return 0;
}
