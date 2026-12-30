/* SPDX-License-Identifier: BSD-2-Clause */
#include <sys/param.h>
#include <sys/kernel.h>
#include <sys/proc.h>
#include <sys/callout.h>
#include <sys/module.h>
#include <sys/spinlock2.h>
#include <sys/systm.h>
#include <sys/thread2.h>
#include <vm/vm.h>
#include <vm/vm_extern.h>
#include <vm/vm_map.h>
#include <vm/vm_param.h>
#include <vm/vm_page.h>
#include <vm/vm_object.h>
#include <vm/vm_pager.h>
#include <machine/clock.h>
#include <machine/specialreg.h>
#include <machine/cpufunc.h>
#include <dev/virtual/nvmm/vmm.h>
#include <dev/virtual/nvmm/vmm_internal.h>
#include <dev/virtual/nvmm/x86/vmm_emul.h>
#include <dev/virtual/nvmm/x86/vmm_lapic.h>
#include "../paging.h"

static int
install_code(struct vmspace *vm)
{
	static const uint8_t code[] = {
		/* SIPI vector zero: distinguish startup from resuming the AP. */
		0xe6, 0x88, 0xe6, 0x89,
		[4 * 6] = 0, 5, 0, 0,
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

		[0x500] = 0xe6, 0x81,	/* ISR: OUT; EOI; IRET */
		0x66, 0x31, 0xc0, 0x66, 0x67, 0xa3, 0xb0, 0, 0xe0, 0xfe, 0xcf,
		/* Unmask slave IRQ0, read master and slave IRR into AX. */
		[0x620] = 0xb0, 0xfe, 0xe6, 0xa1,
		0xe4, 0xa0, 0x88, 0xc4, 0xe4, 0x20, 0xe6, 0x86,
		[4 * 0x42] = 0x20, 5, 0, 0,
		[0x520] = 0x43, 0xeb, 0xdd,	/* INC BX; JMP 0500 */
		[0x530] = 0x31, 0xdb, 0xf4,	/* XOR BX,BX; HLT */
		0x85, 0xdb, 0x74, 0xfc,		/* TEST BX,BX; JZ 0533 */
		0xe6, 0x87,			/* Resumed after MSI */
		[0x540] = 0xfa, 0xf4, 0xe6, 0x90, /* CLI; HLT; OUT */
		[0x560] = 0x66, 0xb8, 0x40, 0, 0, 0,
		0x66, 0x67, 0xa3, 0x80, 0, 0xe0, 0xfe, /* TPR = 0x40 */
		0xfb, 0xf4, 0xe6, 0x90,	/* STI; HLT; OUT */
		[0x570] = 0xeb, 0xfe,		/* JMP . */
		[0x550] = 0x0f, 0x32, 0xe6, 0x83,	/* RDMSR; OUT */
		[0x580] = 0xe4, 0x91, 0xe6, 0x92,	/* IN; OUT */
		0xa3, 2, 0x30, 0xa1, 4, 0x30,		/* MOV word */
		0x66, 0xa3, 8, 0x30, 0x66, 0xa1, 12, 0x30,
		0xe6, 0x93, [0x594] = 0xe4, 0x91,		/* Exit; IN after untrap */
		[0x5b0] = 0x87, 0x06, 4, 0x30, /* XCHG is not scalar I/O. */
		[0x5a0] = 0xa1, 4, 0x30,	/* Unhandled MMIO */
	};
	vm_offset_t addr = 0;
	vm_object_t obj;
	vm_page_t page;
	int error;

	obj = default_pager_alloc(NULL, PAGE_SIZE, VM_PROT_DEFAULT, 0);
	if (obj == NULL)
		return ENOMEM;
	page = vm_page_grab(obj, 0, VM_ALLOC_NORMAL | VM_ALLOC_RETRY |
	    VM_ALLOC_ZERO);
	bcopy(code, (void *)PHYS_TO_DMAP(VM_PAGE_TO_PHYS(page)), sizeof(code));
	vm_page_dirty(page);
	vm_page_wakeup(page);
	error = vm_map_find(&vm->vm_map, obj, NULL, 0, &addr, PAGE_SIZE,
	    PAGE_SIZE, FALSE, VM_MAPTYPE_NORMAL, VM_SUBSYS_MMAP,
	    VM_PROT_ALL, VM_PROT_ALL, 0);
	if (error != KERN_SUCCESS) {
		vm_object_deallocate(obj);
		return ENOMEM;
	}
	return 0;
}

static void
start(vmm_vcpu_t cpu, uint64_t rip)
{
	struct nvmm_vcpu_state *s = vmm_vcpu_state(cpu);

	vmm_vcpu_pull_state(cpu, NVMM_X64_STATE_GPRS | NVMM_X64_STATE_SEGS);
	s->segs[NVMM_X64_SEG_CS].base = 0;
	s->segs[NVMM_X64_SEG_CS].selector = 0;
	s->segs[NVMM_X64_SEG_DS].limit = UINT32_MAX;
	s->segs[NVMM_X64_SEG_DS].attrib.g = 1;
	s->gprs[NVMM_X64_GPR_RIP] = rip;
	s->gprs[NVMM_X64_GPR_RSP] = 0xf00;
	s->gprs[NVMM_X64_GPR_RCX] = 0x10;	/* TSC */
	vmm_vcpu_push_state(cpu, NVMM_X64_STATE_SEGS | NVMM_X64_STATE_GPRS);
}

static int
expect(vmm_vcpu_t cpu, int port)
{
	struct nvmm_vcpu_exit *exit;
	int error, deadline = ticks + hz;

	do {
		error = vmm_vcpu_run(cpu, &exit);
		if (error == ERESTART) {
			lwpkthreaddeferred();
			tsleep(cpu, 0, "kpiyield", 1);
			continue;
		}
		if (error)
			return error;
		if (exit->reason == NVMM_VCPU_EXIT_NONE)
			continue;
		if (exit->reason != NVMM_VCPU_EXIT_IO || exit->u.io.in ||
		    exit->u.io.port != port) {
			kprintf("vmm_kpi: expected %d, exit %jx\n", port,
			    (uintmax_t)exit->reason);
			return EIO;
		}
		vmm_vcpu_pull_state(cpu, NVMM_X64_STATE_GPRS);
		vmm_vcpu_state(cpu)->gprs[NVMM_X64_GPR_RIP] = exit->u.io.npc;
		vmm_vcpu_push_state(cpu, NVMM_X64_STATE_GPRS);
		return 0;
	} while ((int)(ticks - deadline) < 0);
	vmm_vcpu_pull_state(cpu, NVMM_X64_STATE_GPRS);
	kprintf("vmm_kpi: timeout req=%x rip=%jx error=%d reason=%jx\n", mycpu->gd_reqflags,
	    (uintmax_t)vmm_vcpu_state(cpu)->gprs[NVMM_X64_GPR_RIP],
	    error, exit ? (uintmax_t)exit->reason : 0);
	return ETIMEDOUT;
}

struct request {
	vmm_vcpu_t cpu;
	int result;
};

static void
kick(void *arg)
{
	struct request *req = arg;

	req->result = vmm_vcpu_kick(req->cpu);
}

static int
interrupt_run(vmm_vcpu_t cpu)
{
	struct request request = { cpu, ETIMEDOUT };
	struct callout timer;
	int error;

	callout_init_mp(&timer);
	callout_reset_bycpu(&timer, hz / 50 + 1, kick, &request,
	    (mycpuid + 1) % ncpus);
	error = expect(cpu, -1);
	error = error == EINTR ? 0 : EIO;
	callout_drain(&timer);
	callout_terminate(&timer);
	return error ? error : request.result;
}

#define CHECK(expr) do {						\
	int err = (expr);						\
	if (err) {							\
		kprintf("vmm_kpi: %d %s: %d\n", __LINE__, #expr, err);		\
		return err;						\
	}								\
} while (0)

static int
read_device(vmm_vcpu_t cpu, void *arg, struct vmm_io_read *io)
{
	unsigned *steps = arg;

	if (io->address == 0x91 && io->width == VMM_IO_WIDTH_8 && *steps == 0)
		io->value = 0x5a;
	else if (io->address == 0x3004 && io->width == VMM_IO_WIDTH_16 &&
	    *steps == 3)
		io->value = 0xface;
	else if (io->address == 0x300c && io->width == VMM_IO_WIDTH_32 &&
	    *steps == 5)
		io->value = 0xdeadbeef;
	else
		return EIO;
	++*steps;
	return 0;
}

static int
write_device(vmm_vcpu_t cpu, void *arg, const struct vmm_io_write *io)
{
	unsigned *steps = arg;

	if ((io->address == 0x92 && io->width == VMM_IO_WIDTH_8 &&
	    io->value == 0x5a && *steps == 1) ||
	    (io->address == 0x3002 && io->width == VMM_IO_WIDTH_16 &&
	    io->value == 0x5a && *steps == 2) ||
	    (io->address == 0x3008 && io->width == VMM_IO_WIDTH_32 &&
	    io->value == 0xface && *steps == 4)) {
		++*steps;
		return 0;
	}
	return EIO;
}

static int
unhandled(vmm_vcpu_t cpu, uint64_t rip)
{
	struct nvmm_vcpu_exit *exit;
	int error, deadline = ticks + hz;

	start(cpu, rip);
	do {
		error = vmm_vcpu_run(cpu, &exit);
		if (error == ERESTART) {
			lwpkthreaddeferred();
			tsleep(cpu, 0, "kpiyield", 1);
			continue;
		}
		if (error)
			return error;
		if (exit->reason == NVMM_VCPU_EXIT_NONE)
			continue;
		vmm_vcpu_pull_state(cpu, NVMM_X64_STATE_GPRS);
		if (vmm_vcpu_state(cpu)->gprs[NVMM_X64_GPR_RIP] != rip)
			return EIO;
		if (rip == 0x594)
			return exit->reason == NVMM_VCPU_EXIT_IO &&
			    exit->u.io.in && exit->u.io.port == 0x91 ? 0 : EIO;
		return exit->reason == NVMM_VCPU_EXIT_MEMORY &&
		    exit->u.mem.gpa == 0x3004 ? 0 : EIO;
	} while ((int)(ticks - deadline) < 0);
	return ETIMEDOUT;
}

static int
check_io(vmm_machine_t m, vmm_vcpu_t cpu)
{
	vmm_io_t io[4];
	unsigned steps = 0;

	CHECK(vmm_machine_trap_pio_read(m, 0x90, 4,
	    read_device, &steps, &io[0]));
	CHECK(vmm_machine_trap_pio_write(m, 0x90, 3,
	    write_device, &steps, &io[1]));
	CHECK(vmm_machine_trap_mmio_read(m, 0x3000, 16,
	    read_device, &steps, &io[2]));
	CHECK(vmm_machine_trap_mmio_write(m, 0x3000, 16,
	    write_device, &steps, &io[3]));
	start(cpu, 0x580);
	vmm_vcpu_state(cpu)->gprs[NVMM_X64_GPR_RAX] = 0;
	vmm_vcpu_push_state(cpu, NVMM_X64_STATE_GPRS);
	CHECK(expect(cpu, 0x93));
	if (steps != 6 ||
	    vmm_vcpu_state(cpu)->gprs[NVMM_X64_GPR_RAX] != 0xdeadbeef)
		return EIO;
	CHECK(unhandled(cpu, 0x5b0));
	for (unsigned i = 0; i < nitems(io); i++)
		CHECK(vmm_machine_untrap(m, io[i]));
	CHECK(unhandled(cpu, 0x594));
	CHECK(unhandled(cpu, 0x5a0));
	return 0;
}

struct msi_request {
	struct spinlock lock;
	vmm_machine_t machine;
	int result;
};

static void
post_msi(void *arg)
{
	struct msi_request *req = arg;

	spin_lock(&req->lock);
	req->result = vmm_machine_send_msi(req->machine, 0xfee00000, 0x42);
	spin_unlock(&req->lock);
}

/* The watchdog must never be the reason an unbounded wait returns. */
static int
check_msi(vmm_machine_t m, vmm_vcpu_t cpu)
{
	struct msi_request msi = { .machine = m };
	struct request watchdog = { cpu, ETIMEDOUT };
	struct callout timer, timeout;
	int error = 0;

	spin_init(&msi.lock, "msitest");
	callout_init_mp(&timer);
	callout_init_mp(&timeout);
	for (int i = 0; i < 12 && !error; i++) {
		start(cpu, 0x530);
		msi.result = ETIMEDOUT;
		callout_reset_bycpu(&timeout, hz, kick, &watchdog,
		    (mycpuid + 1) % ncpus);
		callout_reset_bycpu(&timer, (i % 3) + 1, post_msi, &msi,
		    (mycpuid + 1) % ncpus);
		error = expect(cpu, 0x81);
		callout_drain(&timer);
		callout_drain(&timeout);
		if (!error && (msi.result || watchdog.result != ETIMEDOUT))
			error = EIO;
		if (!error)
			error = expect(cpu, 0x87);
	}
	callout_terminate(&timeout);
	callout_terminate(&timer);
	spin_uninit(&msi.lock);
	return error;
}

static int
exercise(vmm_machine_t m, vmm_vcpu_t cpu, vmm_vcpu_t ap)
{
	const struct nvmm_vcpu_event ud = {
		.type = NVMM_VCPU_EVENT_EXCP, .vector = 6
	};

	start(cpu, 0x550);
	CHECK(expect(cpu, 0x83));
	if (CPUMASK_TESTZERO(m->vm->vm_pmap.pm_active) ||
	    vmm_machine_destroy(m) != EBUSY ||
	    CPUMASK_TESTZERO(m->vm->vm_pmap.pm_active))
		return EIO;
	CHECK(interrupt_run(ap));
	if (vmm_machine_set_irq_line(m, 24, true) != EINVAL)
		return EIO;
	CHECK(vmm_machine_set_irq_line(m, 2, true));
	start(cpu, 0x620);
	CHECK(expect(cpu, 0x86));
	if ((vmm_vcpu_state(cpu)->gprs[NVMM_X64_GPR_RAX] & 0xffff) != 0)
		return EIO;
	CHECK(vmm_machine_set_irq_line(m, 2, false));
	CHECK(vmm_machine_set_irq_line(m, 0, true));
	CHECK(vmm_machine_set_irq_line(m, 8, true));
	start(cpu, 0x620);
	CHECK(expect(cpu, 0x86));
	/* Master IRQ0 and cascade, slave IRQ0. */
	if ((vmm_vcpu_state(cpu)->gprs[NVMM_X64_GPR_RAX] & 0xffff) != 0x105)
		return EIO;
	CHECK(vmm_machine_set_irq_line(m, 8, false));
	CHECK(vmm_machine_set_irq_line(m, 0, false));
	start(cpu, 0x400);
	CHECK(expect(cpu, 0x80));
	CHECK(vmm_machine_set_irq_line(m, 17, true));
	CHECK(expect(cpu, 0x81));
	CHECK(vmm_machine_set_irq_line(m, 17, false));
	/*
	 * Model a hardware edge EOI that retired without an exit.
	 * The level on vector 0x41 is now in service, not queued.
	 */
	if (cpu->lapic->machine->physical_table != NULL)
		cpu->lapic->level[1] |= 2;
	CHECK(expect(cpu, 0x82));
	if (vmm_lapic_load(cpu->lapic, VMM_APIC_TMR_BASE + 0x20) & 2)
		return EIO;
	CHECK(vmm_machine_send_msi(m, 0xfee00000, 0x41));
	CHECK(expect(cpu, 0x81));
	CHECK(expect(cpu, 0x85));
	CHECK(check_msi(m, cpu));
	CHECK(check_io(m, cpu));
	start(cpu, 0x570);
	CHECK(interrupt_run(cpu));
	/* A kick stops the host run, not the guest's CLI; HLT. */
	start(cpu, 0x540);
	CHECK(interrupt_run(cpu));
	if (!cpu->halted)
		return EIO;
	CHECK(vmm_machine_send_msi(m, 0xfee00000, 0x41));
	CHECK(interrupt_run(cpu));
	CHECK(vmm_vcpu_inject(cpu, &ud));
	if (vmm_vcpu_inject(cpu, &ud) != EBUSY)
		return EIO;
	CHECK(expect(cpu, 0x81));
	return 0;
}

static int
check_reuse(vmm_machine_t m, vmm_vcpu_t *cpu)
{
	const struct nvmm_vcpu_event ud = {
		.type = NVMM_VCPU_EVENT_EXCP, .vector = 6
	};

	/* Leave an event, a wakeup and a kick pending in the old slot. */
	CHECK(vmm_machine_send_msi(m, 0xfee00000, 0x41));
	CHECK(vmm_vcpu_inject(*cpu, &ud));
	CHECK(vmm_vcpu_kick(*cpu));
	CHECK(vmm_vcpu_destroy(*cpu));
	CHECK(vmm_vcpu_create(m, 0, cpu));

	start(*cpu, 0x400);
	CHECK(expect(*cpu, 0x80));
	CHECK(expect(*cpu, 0x82));	/* STI must not deliver the old MSI. */
	start(*cpu, 0x560);
	CHECK(interrupt_run(*cpu));
	if (!(*cpu)->halted)
		return EIO;
	/* IF is set, but TPR masks the entire priority class. */
	CHECK(vmm_machine_send_msi(m, 0xfee00000, 0x41));
	CHECK(interrupt_run(*cpu));
	return 0;
}

/* Exercise software fetch even when SVM supplies instruction bytes. */
static int
check_paging(struct vmspace *vm, vmm_machine_t m)
{
	struct nvmm_vcpu_state state;
	vm_offset_t addr = TABLE_GPA;
	vm_page_t held[6];
	void *pages[7];
	vm_object_t obj;
	uint8_t data[4];
	int error;

	obj = default_pager_alloc(NULL, 6 * PAGE_SIZE, VM_PROT_DEFAULT, 0);
	if (obj == NULL)
		return ENOMEM;
	for (unsigned n = 0; n < 6; n++) {
		held[n] = vm_page_grab(obj, n, VM_ALLOC_NORMAL | VM_ALLOC_RETRY |
		    VM_ALLOC_ZERO);
		pages[n + 1] = (void *)PHYS_TO_DMAP(VM_PAGE_TO_PHYS(held[n]));
		vm_page_hold(held[n]);
		vm_page_dirty(held[n]);
		vm_page_wakeup(held[n]);
	}
	error = vm_map_find(&vm->vm_map, obj, NULL, 0, &addr, 6 * PAGE_SIZE,
	    PAGE_SIZE, FALSE, VM_MAPTYPE_NORMAL, VM_SUBSYS_MMAP,
	    VM_PROT_READ, VM_PROT_READ, 0);
	if (error) {
		for (unsigned n = 0; n < 6; n++)
			vm_page_unhold(held[n]);
		vm_object_deallocate(obj);
		return ENOMEM;
	}
	memcpy((char *)pages[5] + PAGE_SIZE - 2, "ab", 2);
	memcpy(pages[6], "cd", 2);
	for (unsigned i = 0; i < nitems(walks); i++) {
		size_t len;

		setup_walk(i, &state, pages);
		len = vmm_fetch_instruction(m, &state, CODE_GPA + PAGE_SIZE - 2,
		    data, sizeof(data));
		if (len != walks[i].bytes || memcmp(data, "abcd", len)) {
			kprintf("vmm_kpi: walk %u returned %zu bytes, expected %u\n",
			    i, len, walks[i].bytes);
			error = EIO;
			break;
		}
		/* A fetch must not change Accessed or Dirty, even on failure. */
		for (unsigned n = 1; n <= 4; n++) {
			const uint32_t *entries = pages[n];
			for (unsigned j = 0; j < PAGE_SIZE / 4; j++) {
				if (entries[j] & 0x60) {
					kprintf("vmm_kpi: walk %u changed A/D\n", i);
					error = EIO;
					goto done;
				}
			}
		}
	}
	/* A large-page GPA above bit 47 must not alias low RAM. */
	((uint64_t *)pages[2])[0] = (1ULL << 48) | 0x83;
	if (vmm_fetch_instruction(m, &state, CODE_GPA, data, sizeof(data))) {
		kprintf("vmm_kpi: large GPA truncated\n");
		error = EIO;
	}
	/* A present entry can still point outside guest RAM. */
	((uint64_t *)pages[1])[0] = 0x9003;
	if (vmm_fetch_instruction(m, &state, CODE_GPA, data, sizeof(data)))
		error = EIO;
done:
	for (unsigned n = 0; n < 6; n++) {
		/* Only our test fixture should still hold the page. */
		if (held[n]->hold_count != 1) {
			kprintf("vmm_kpi: page %u holds %d\n", n, held[n]->hold_count);
			error = EIO;
		}
		vm_page_unhold(held[n]);
	}
	return error;
}

struct route_test {
	struct spinlock lock;
	struct callout timer;
	vmm_machine_t machine;
	volatile int stop;
	unsigned hits, misses;
	int error;
};

static void
route_msi(void *arg)
{
	struct route_test *test = arg;
	int error;

	if (atomic_load_acq_int(&test->stop))
		return;
	spin_lock(&test->lock);
	error = vmm_machine_send_msi(test->machine, 0xfee01000, 0x41);
	spin_unlock(&test->lock);
	if (error == 0)
		test->hits++;
	else if (error == ENOENT)
		test->misses++;
	else
		test->error = error;
	callout_reset_bycpu(&test->timer, 1, route_msi, test, mycpuid);
}

static int
check_routes(vmm_machine_t m, vmm_vcpu_t *ap)
{
	struct route_test test = { .machine = m };
	int error = 0;

	spin_init(&test.lock, "routetest");
	callout_init_mp(&test.timer);
	callout_reset_bycpu(&test.timer, 1, route_msi, &test,
	    (mycpuid + 1) % ncpus);
	for (int i = 0; i < 32; ++i) {
		error = vmm_machine_configure_irqchip(m, NVMM_MACH_CONF_IRQCHIP_RESET);
		if (error)
			break;
		tsleep(&test, 0, "msihit", 2);
		error = vmm_vcpu_destroy(*ap);
		if (error)
			break;
		*ap = NULL;
		tsleep(&test, 0, "msimiss", 2);
		error = vmm_vcpu_create(m, 1, ap);
		if (error)
			break;
	}
	atomic_store_rel_int(&test.stop, 1);
	callout_drain(&test.timer);
	callout_terminate(&test.timer);
	spin_uninit(&test.lock);
	if (error)
		return error;
	if (test.error || test.hits == 0 || test.misses == 0)
		return EIO;
	return 0;
}

static int
probe(void)
{
	struct vmspace *vm;
	vmm_machine_t m;
	vmm_vcpu_t cpu = NULL, ap = NULL;
	int error, cleanup;

	vm = vmspace_alloc(VM_MIN_USER_ADDRESS, VM_MAX_USER_ADDRESS);
	if (vm == NULL)
		return ENOMEM;
	error = vmm_machine_create(vm, &m);
	if (error)
		goto done;
	error = install_code(vm);
	if (!error)
		error = vmm_vcpu_create(m, 0, &cpu);
	if (!error)
		error = vmm_vcpu_create(m, 1, &ap);
	if (!error)
		error = exercise(m, cpu, ap);
	if (!error)
		error = check_reuse(m, &cpu);
	if (!error)
		error = check_routes(m, &ap);
	if (!error)
		error = check_paging(vm, m);
	if (ap && (cleanup = vmm_vcpu_destroy(ap)) != 0)
		error = cleanup;
	if (cpu && (cleanup = vmm_vcpu_destroy(cpu)) != 0)
		error = cleanup;
	cleanup = vmm_machine_destroy(m);
	if (cleanup)
		return cleanup;
done:
	if (!CPUMASK_TESTZERO(vm->vm_pmap.pm_active))
		return EIO;
	vmspace_rel(vm);
	return error;
}

static int
kpi_event(module_t mod, int type, void *arg)
{
	int error;

	if (type != MOD_LOAD)
		return type == MOD_UNLOAD ? 0 : EOPNOTSUPP;
	error = probe();
	kprintf("vmm_kpi: %s (%d)\n", error ? "FAIL" : "PASS", error);
	return error;
}

static moduledata_t kpi_mod = { "vmm_kpi", kpi_event, NULL };
DECLARE_MODULE(vmm_kpi, kpi_mod, SI_SUB_PSEUDO, SI_ORDER_ANY);
MODULE_DEPEND(vmm_kpi, nvmm, NVMM_KERN_VERSION, NVMM_KERN_VERSION,
    NVMM_KERN_VERSION);
