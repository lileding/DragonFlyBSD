/*-
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE
 * COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT
 * OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include "use_efirt.h"

#include <sys/types.h>
#include <sys/param.h>
#include <sys/linker.h>
#include <sys/systm.h>
#include <sys/globaldata.h>
#include <sys/thread.h>
#include <sys/thread2.h>
#include <sys/proc.h>
#include <sys/lwp.h>
#include <sys/interrupt.h>
#include <sys/machintr.h>
#include <sys/msgbuf.h>
#include <sys/ptrace.h>
#include <sys/kerneldump.h>
#include <sys/memrange.h>
#include <sys/sysmsg.h>
#include <sys/sysproto.h>
#include <sys/signal2.h>
#include <sys/reg.h>
#include <sys/cons.h>
#include <sys/buf.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/efi.h>
#include <sys/eventhandler.h>
#include <sys/reboot.h>
#include <machine/metadata.h>
#include <machine/framebuffer.h>
#include <machine/pte.h>
#include <sys/sysctl.h>
#include <machine/cpu.h>
#include <machine/cpumask.h>
#include <machine/smp.h>
#include <machine/md_var.h>
#include <machine/globaldata.h>
#include <machine/pcb.h>
#include <machine/vmparam.h>
#include <machine/clock.h>
#include <cpu/tls.h>
#include <vm/vm.h>
#include <vm/vm_extern.h>
#include <vm/vm_kern.h>
#include <vm/vm_pager.h>
#include <vm/pmap.h>
#include <machine/armreg.h>
#include <machine/gic.h>
#include <dev/serial/pl011/pl011_reg.h>
#include "opt_pl011.h"

/* procfs prototypes - avoid including procfs.h due to vop dependencies */
int procfs_sstep(struct lwp *);
int procfs_read_regs(struct lwp *, struct reg *);
int procfs_write_regs(struct lwp *, struct reg *);
int procfs_read_fpregs(struct lwp *, struct fpreg *);
int procfs_write_fpregs(struct lwp *, struct fpreg *);
int procfs_read_dbregs(struct lwp *, struct dbreg *);
int procfs_write_dbregs(struct lwp *, struct dbreg *);

static int
md_strcmp(const char *a, const char *b)
{
	while (*a != '\0' && *a == *b) {
		a++;
		b++;
	}
	return ((unsigned char)*a - (unsigned char)*b);
}

char machine[] = MACHINE;
SYSCTL_STRING(_hw, HW_MACHINE, machine, CTLFLAG_RD,
    machine, 0, "Machine class");

static char cpu_model[] = "ARM 64-bit";
SYSCTL_STRING(_hw, HW_MODEL, model, CTLFLAG_RD,
    cpu_model, 0, "Machine model");

#define	ARM64_KERNBASE	0xffffff8000000000ULL

/*
 * arm64_kern_physbase - Physical address where the kernel was loaded.
 *
 * This is detected at runtime by locore.s (get_load_phys_addr) and stored
 * here before calling initarm(). The EFI loader can place the kernel at
 * any physical address, so we cannot hardcode this.
 *
 * Set by locore.s, used by arm64_pmap_bootstrap() to build correct page
 * table mappings for KERNBASE -> actual physical load address.
 */
uint64_t arm64_kern_physbase;
static uint64_t arm64_mpidr[GIC_MAX_CPUS];
int naps;	/* AP count used by SI_BOOT2_CPU_TOPOLOGY */

typedef u_long vm_offset_t;

/*
 * PTE block flags for normal memory (using MAIR index 2 = write-back):
 *   Bits [1:0]  = 0x1  (block descriptor)
 *   Bits [4:2]  = 0x2  (MAIR index 2 = write-back)
 *   Bits [9:8]  = 0x3  (inner shareable)
 *   Bit  [10]   = 0x1  (access flag)
 * Must match locore.s PTE_BLOCK_NORMAL (lower 12 bits: 0x709)
 */
#define	PTE_BLOCK_NORMAL_FLAGS	0x709

/*
 * PTE block flags for device memory (using MAIR index 0 = device-nGnRnE):
 *   Bits [1:0]  = 0x1  (block descriptor)
 *   Bits [4:2]  = 0x0  (MAIR index 0 = device-nGnRnE)
 *   Bit  [10]   = 0x1  (access flag)
 *   Bit  [53]   = 0x1  (PXN - privileged execute never)
 *   Bit  [54]   = 0x1  (UXN - user execute never)
 */
#define	PTE_BLOCK_DEVICE_FLAGS	0x0060000000000701ULL

#define	ARM64_MAX_PHYSMEM_RANGES	16

struct arm64_phys_range {
	u_int64_t	start;
	u_int64_t	end;
};

static struct arm64_phys_range arm64_physmem[ARM64_MAX_PHYSMEM_RANGES];
static int arm64_physmem_count;

static u_int64_t arm64_boot_alloc_base;
static u_int64_t arm64_boot_alloc_end;
static u_int64_t arm64_boot_alloc_next;
uint64_t arm64_ttbr1_candidate;
static uintptr_t arm64_kernend;		/* VA of kernel end from loader */

/*
 * Early boot globaldata and thread0.
 * These are minimal structures needed for cninit() to work.
 * The token subsystem requires curthread to be valid.
 * thread0 is declared in <sys/proc.h> (from kern/init_main.c).
 */
static struct mdglobaldata arm64_gd0 __attribute__((aligned(64)));
static struct arm64_privatespace arm64_prvspace0 __attribute__((aligned(PAGE_SIZE)));

/*
 * proc0paddr - stack area for thread0/proc0.
 * This is passed to mi_proc0init() which calls lwkt_init_thread().
 * Size is LWKT_THREAD_STACK = UPAGES * PAGE_SIZE.
 */
char proc0paddr_buff[LWKT_THREAD_STACK] __attribute__((aligned(PAGE_SIZE)));
struct user *proc0paddr;
static struct trapframe proc0_tf;

/*
 * TTBR0 while no process address space is loaded: the boot page table
 * for now.  See cpu_heavy_restore and cpu_exit_switch.
 */
uint64_t arm64_kernel_ttbr0;

/*
 * Early message buffer - statically allocated.
 * Use a smaller size (64KB) for early boot. The real msgbuf will be
 * allocated from VM later. MSGBUF_SIZE is 1MB which is too large for
 * static allocation.
 */
#define	ARM64_EARLY_MSGBUF_SIZE	(64 * 1024)
static char arm64_msgbuf[ARM64_EARLY_MSGBUF_SIZE] __attribute__((aligned(PAGE_SIZE)));

/*
 * cpu_startup() support - buffer cache and VM submap initialization.
 * Maximum size of the buf array (512MB).
 */
#define	MAXBUFSTRUCTSIZE	((size_t)512 * 1024 * 1024)

static vm_offset_t buffer_sva, buffer_eva;
vm_offset_t clean_sva, clean_eva;
static vm_offset_t pager_sva, pager_eva;

/*
 * arm64_init_globaldata - Initialize CPU 0 globaldata early in boot.
 *
 * This sets up the minimum needed for the kernel to function:
 * - curthread points to thread0
 * - x18 register holds globaldata pointer (ARM64 per-CPU convention)
 * - Tokens work (curthread must be valid, td_toks_stop initialized)
 *
 * Called before cninit(), so uart_puts() is used for debug output.
 */
static void
arm64_init_globaldata(void)
{
	struct mdglobaldata *gd = &arm64_gd0;

	/* Zero out the globaldata structure */
	bzero(gd, sizeof(*gd));

	/* Link to private space (contains idle stack) */
	gd->gd_prvspace = &arm64_prvspace0;

	/*
	 * Note: on both UP and SMP curthread must be set non-NULL
	 * early in the boot sequence because the system assumes
	 * that 'curthread' is never NULL.
	 */
	gd->mi.gd_curthread = &thread0;
	gd->mi.gd_cpuid = 0;
	thread0.td_gd = &gd->mi;

	/*
	 * Initialize thread0's token array.
	 * This is CRITICAL - the token subsystem checks td_toks_stop
	 * to verify no tokens are held before releasing.
	 */
	thread0.td_toks_stop = &thread0.td_toks_base;

	/*
	 * Set x18 to point to our globaldata structure.
	 * This is the ARM64 convention for per-CPU data (like GS base on x86).
	 */
	__asm __volatile("mov x18, %0" :: "r" (gd) : "x18");

	/*
	 * TPIDR_EL1 keeps a copy: exception entry from EL0 reloads x18
	 * from it, since user code may change x18.
	 */
	__asm __volatile("msr tpidr_el1, %0" :: "r" (gd));

	__asm __volatile("mrs %0, ttbr0_el1" : "=r" (arm64_kernel_ttbr0));

	/*
	 * Let EL0 and EL1 use the FP/SIMD registers (CPACR_EL1.FPEN = 3).
	 * The kernel is built with -mgeneral-regs-only: only the switch
	 * and save/restore code touches them, for user state.
	 */
	__asm __volatile("msr cpacr_el1, %0; isb" : : "r" (3UL << 20));
}

/*
 * arm64_gdinit_full - Complete globaldata initialization.
 *
 * Called after init_param1() to finish setting up globaldata,
 * proc0, lwp0, and thread0 for full kernel operation.
 */
static void
arm64_gdinit_full(void)
{
	struct mdglobaldata *gd = &arm64_gd0;

	/*
	 * Machine-independent globaldata initialization.
	 * Sets up systimerq, cpumask, lwkt queues, sleep structures, etc.
	 */
	mi_gdinit(&gd->mi, 0);

	/*
	 * Machine-dependent globaldata initialization.
	 * Sets up the idle thread for this CPU.
	 */
	cpu_gdinit(gd, 0);

	/*
	 * Set up proc0paddr and initialize proc0/lwp0/thread0.
	 * This links thread0 to proc0 and lwp0, sets up the scheduler,
	 * and marks thread0 as running.
	 */
	proc0paddr = (struct user *)proc0paddr_buff;
	mi_proc0init(&gd->mi, proc0paddr);

	/*
	 * lwp0 never runs in user mode, but fork copies the parent's trap
	 * frame: give it one (it is what init starts with).
	 */
	lwp0.lwp_md.md_regs = &proc0_tf;
	lwkt_token_pool_init();
}

static void uart_puts(const char *str);
static void uart_puthex(u_int64_t value);

static void
arm64_zero_page(u_int64_t addr)
{
	volatile u_int64_t *p = (volatile u_int64_t *)(uintptr_t)addr;
	for (u_int64_t i = 0; i < (4096 / sizeof(u_int64_t)); i++)
		p[i] = 0;
}

static u_int64_t
arm64_boot_alloc(u_int64_t size, u_int64_t align)
{
	u_int64_t addr;

	if (align == 0)
		align = 4096;
	addr = roundup(arm64_boot_alloc_next, align);
	if (addr + size > arm64_boot_alloc_end)
		return (0);
	arm64_boot_alloc_next = addr + size;
	return (addr);
}

/*
 * EFI does not necessarily list MMIO devices. Only known WB RAM gets
 * a Normal mapping; unreported pages retain Device attributes.
 */
static uint64_t
arm64_wb_bytes(const struct efi_map_header *map, uint64_t start, uint64_t size)
{
	const uint8_t *entries = (const uint8_t *)map + roundup2(sizeof(*map), 16);
	const struct efi_md *md;
	uint64_t first, end, covered = 0;

	for (uint64_t off = 0; off < map->memory_size; off += map->descriptor_size) {
		md = (const struct efi_md *)(entries + off);
		if ((md->md_attr & EFI_MD_ATTR_WB) == 0)
			continue;
		if (!(md->md_type >= EFI_MD_TYPE_CODE &&
		    md->md_type <= EFI_MD_TYPE_FREE) &&
		    md->md_type != EFI_MD_TYPE_RECLAIM &&
		    md->md_type != EFI_MD_TYPE_FIRMWARE)
			continue;
		first = MAX(start, md->md_phys);
		end = MIN(start + size, md->md_phys + (md->md_pages << EFI_PAGE_SHIFT));
		if (first < end)
			covered += end - first;
	}
	return (covered);
}

static uint64_t
arm64_dmap_alloc_table(void)
{
	uint64_t pa = arm64_boot_alloc(PAGE_SIZE, PAGE_SIZE);

	if (pa == 0) {
		uart_puts("[arm64] DMAP: table allocation failed\r\n");
		for (;;)
			__asm __volatile("wfe");
	}
	arm64_zero_page(pa);
	return (pa);
}

static uint64_t
arm64_dmap_entry(const struct efi_map_header *map, uint64_t pa)
{
	uint64_t covered = arm64_wb_bytes(map, pa, L2_SIZE);
	uint64_t *l3, page, flags;

	if (covered == L2_SIZE)
		return (pa | PTE_BLOCK_NORMAL_FLAGS);
	if (covered == 0)
		return (pa | PTE_BLOCK_DEVICE_FLAGS);

	l3 = (uint64_t *)arm64_dmap_alloc_table();
	for (int i = 0; i < Ln_ENTRIES; i++) {
		page = pa + i * PAGE_SIZE;
		flags = arm64_wb_bytes(map, page, PAGE_SIZE) == PAGE_SIZE ?
		    PTE_BLOCK_NORMAL_FLAGS : PTE_BLOCK_DEVICE_FLAGS;
		l3[i] = page | flags | ATTR_DESCR_TYPE_PAGE;
	}
	return ((uint64_t)l3 | L2_TABLE);
}

static void
arm64_pmap_bootstrap(struct arm64_phys_range *ranges, int count,
    const struct efi_map_header *map)
{
	u_int64_t best_size;
	int best;
	u_int64_t pa;
	u_int64_t va;
	u_int64_t *l0, *l1, *l2;

	if (count == 0) {
		uart_puts("[arm64] pmap bootstrap: no ranges\r\n");
		return;
	}

	best = 0;
	best_size = ranges[0].end - ranges[0].start;
	for (int i = 1; i < count; i++) {
		u_int64_t size = ranges[i].end - ranges[i].start;
		if (size > best_size) {
			best = i;
			best_size = size;
		}
	}

	uart_puts("[arm64] pmap bootstrap: largest range 0x");
	uart_puthex(ranges[best].start);
	uart_puts("-0x");
	uart_puthex(ranges[best].end);
	uart_puts("\r\n");

	arm64_boot_alloc_base = roundup(ranges[best].start, 4096);
	arm64_boot_alloc_end = ranges[best].end;
	arm64_boot_alloc_next = arm64_boot_alloc_base;

	uart_puts("[arm64] boot_alloc range 0x");
	uart_puthex(arm64_boot_alloc_base);
	uart_puts("-0x");
	uart_puthex(arm64_boot_alloc_end);
	uart_puts("\r\n");

	u_int64_t scratch = arm64_boot_alloc(2 * 4096, 4096);
	if (scratch != 0) {
		uart_puts("[arm64] boot_alloc scratch 0x");
		uart_puthex(scratch);
		uart_puts("-0x");
		uart_puthex(scratch + (2 * 4096));
		uart_puts("\r\n");
	} else {
		uart_puts("[arm64] boot_alloc scratch failed\r\n");
	}

	u_int64_t pt = arm64_boot_alloc(2 * 4096, 4096);
	if (pt != 0) {
		uart_puts("[arm64] boot_alloc pt 0x");
		uart_puthex(pt);
		uart_puts("-0x");
		uart_puthex(pt + (2 * 4096));
		uart_puts("\r\n");

		arm64_zero_page(pt);
		arm64_zero_page(pt + 4096);
		((u_int64_t *)(uintptr_t)pt)[0] =
		    ((pt + 4096) & ~0xfffULL) | 0x3;
		((u_int64_t *)(uintptr_t)pt)[511] =
		    ((pt + 4096) & ~0xfffULL) | 0x3;

		u_int64_t l2_kern = arm64_boot_alloc(4096, 4096);
		if (l2_kern != 0) {
			arm64_zero_page(l2_kern);
			((u_int64_t *)(uintptr_t)(pt + 4096))[0] =
			    (l2_kern & ~0xfffULL) | 0x3;
			/*
			 * Map 16MB of kernel space (8 x 2MB blocks).
			 * kernend is around 0x40cb0000 (~12MB), so we need
			 * at least 7 entries. Map 8 to be safe.
			 *
			 * Use arm64_kern_physbase (set by locore.s) as the
			 * base physical address. The kernel may be loaded
			 * anywhere by the EFI loader.
			 */
			for (int i = 0; i < 8; i++) {
				((u_int64_t *)(uintptr_t)l2_kern)[i] =
				    (arm64_kern_physbase + (i * 0x200000)) |
				    PTE_BLOCK_NORMAL_FLAGS;
			}
			uart_puts("[arm64] pt l2=0x");
			uart_puthex(l2_kern);
			uart_puts(" (8 entries, 16MB)\r\n");
		} else {
			uart_puts("[arm64] boot_alloc l2 failed\r\n");
		}
		arm64_ttbr1_candidate = pt;
		uart_puts("[arm64] pt l0[0]=0x");
		uart_puthex(((u_int64_t *)(uintptr_t)pt)[0]);
		uart_puts("\r\n");
		uart_puts("[arm64] pt l1[0]=0x");
		uart_puthex(((u_int64_t *)(uintptr_t)(pt + 4096))[0]);
		uart_puts("\r\n");
	} else {
		uart_puts("[arm64] boot_alloc pt failed\r\n");
		return;
	}

	/*
	 * Now set up DMAP (Direct Map) for all physical memory.
	 *
	 * DMAP maps all physical memory into kernel VA space at a fixed offset:
	 *   DMAP_MIN_ADDRESS = 0xffffa00000000000
	 *   PHYS_TO_DMAP(pa) = (pa - dmap_phys_base) + DMAP_MIN_ADDRESS
	 *
	 * We use 2MB block mappings (L2 level) for efficiency.
	 *
	 * L0 index for DMAP_MIN_ADDRESS: (0xffffa00000000000 >> 39) & 0x1FF = 500
	 * L0 index for KERNBASE:         (0xffffff8000000000 >> 39) & 0x1FF = 510
	 * So DMAP and kernel use different L0 entries - no conflict.
	 */

	/* Keep the existing direct-map extent, including unreported MMIO. */
	dmap_phys_base = 0;
	dmap_phys_max = 0;
	for (int i = 0; i < count; i++) {
		if (ranges[i].end > dmap_phys_max)
			dmap_phys_max = ranges[i].end;
	}
	dmap_phys_max = (dmap_phys_max + 0x1fffffULL) & ~0x1fffffULL;  /* 2MB align up */

	uart_puts("[arm64] DMAP: phys_base=0x");
	uart_puthex(dmap_phys_base);
	uart_puts(" phys_max=0x");
	uart_puthex(dmap_phys_max);
	uart_puts("\r\n");

	/*
	 * Calculate how many 2MB blocks we need.
	 * Each L2 table covers 512 * 2MB = 1GB.
	 * Each L1 entry points to an L2 table (or is a 1GB block, but we use tables).
	 * Each L0 entry points to an L1 table covering 512GB.
	 */
	l0 = (u_int64_t *)(uintptr_t)pt;  /* Reuse the L0 table */

	for (pa = dmap_phys_base; pa < dmap_phys_max; pa += 0x200000) {
		int l0_idx, l1_idx, l2_idx;

		/* Calculate DMAP VA for this PA */
		va = 0xffffa00000000000ULL + (pa - dmap_phys_base);

		/* Extract page table indices */
		l0_idx = (va >> 39) & 0x1ff;
		l1_idx = (va >> 30) & 0x1ff;
		l2_idx = (va >> 21) & 0x1ff;

		/* Ensure L1 table exists for this L0 index */
		if ((l0[l0_idx] & 0x3) != 0x3) {
			u_int64_t new_l1 = arm64_dmap_alloc_table();
			l0[l0_idx] = (new_l1 & ~0xfffULL) | 0x3;
		}
		l1 = (u_int64_t *)(uintptr_t)(l0[l0_idx] & ~0xfffULL);

		/* Ensure L2 table exists for this L1 index */
		if ((l1[l1_idx] & 0x3) != 0x3) {
			u_int64_t new_l2 = arm64_dmap_alloc_table();
			l1[l1_idx] = (new_l2 & ~0xfffULL) | 0x3;
		}
		l2 = (u_int64_t *)(uintptr_t)(l1[l1_idx] & ~0xfffULL);

		l2[l2_idx] = arm64_dmap_entry(map, pa);
	}

	/* Set dmap_max_addr */
	dmap_max_addr = 0xffffa00000000000ULL + (dmap_phys_max - dmap_phys_base);

	uart_puts("[arm64] DMAP: mapped 0x");
	uart_puthex(dmap_phys_base);
	uart_puts("-0x");
	uart_puthex(dmap_phys_max);
	uart_puts(" -> 0xffffa00000000000-0x");
	uart_puthex(dmap_max_addr);
	uart_puts("\r\n");
}

static void
arm64_ttbr1_switch(void)
{
	u_int64_t current;

	__asm __volatile("mrs %0, ttbr1_el1" : "=r" (current));
	uart_puts("[arm64] ttbr1 current=0x");
	uart_puthex(current);
	uart_puts("\r\n");
	uart_puts("[arm64] ttbr1 candidate=0x");
	uart_puthex(arm64_ttbr1_candidate);
	uart_puts("\r\n");
	if (arm64_ttbr1_candidate == 0)
		return;

	uart_puts("[arm64] ttbr1 switching...\r\n");

	/*
	 * Switch to the new TTBR1 page tables created by arm64_pmap_bootstrap().
	 * These include proper DMAP mappings and a more complete kernel mapping.
	 *
	 * Since locore.s now jumps to high VA after enabling the MMU, we're
	 * already running at kernel virtual addresses. The new page tables
	 * must map the same kernel VAs, so execution continues seamlessly.
	 *
	 * No trampoline is needed - we're already at high VA and the new
	 * page tables also map the kernel at KERNBASE.
	 */
	__asm __volatile(
	    "dsb sy\n"
	    "msr ttbr1_el1, %0\n"
	    "isb\n"
	    "tlbi vmalle1\n"
	    "dsb sy\n"
	    "isb\n"
	    :: "r" (arm64_ttbr1_candidate) : "memory");

	uart_puts("[arm64] ttbr1 switch done\r\n");
}

static volatile u_int32_t *uart_base;

/* Place the UART alias above TTBR0's low identity mapping. */
#define BOOT_UART_VA	(1ULL << 32)

extern uint64_t ttbr0_l1[];

static void
arm64_map_boot_uart(vm_paddr_t base)
{
	static uint64_t l2[Ln_ENTRIES] __aligned(PAGE_SIZE);
	static uint64_t l3[Ln_ENTRIES] __aligned(PAGE_SIZE);

	l3[0] = trunc_page(base) | PTE_BLOCK_DEVICE_FLAGS |
	    ATTR_DESCR_TYPE_PAGE | ATTR_S1_nG;
	l2[0] = ((uintptr_t)l3 - KERNBASE + arm64_kern_physbase) | L2_TABLE;
	__asm __volatile("dsb ishst" ::: "memory");
	ttbr0_l1[pmap_l1_index(BOOT_UART_VA)] =
	    ((uintptr_t)l2 - KERNBASE + arm64_kern_physbase) | L1_TABLE;
	__asm __volatile("dsb ishst; isb" ::: "memory");
	uart_base = (volatile uint32_t *)(BOOT_UART_VA + (base & PAGE_MASK));
}

static const u_int32_t modinfo_end = 0x0000;
static const u_int32_t modinfo_name = 0x0001;
static const u_int32_t modinfo_metadata = 0x8000;
static const u_int32_t modinfomd_kernend = 0x0008;

uintptr_t boot_modulep;
char *ptvmmap;

uintptr_t efi_systbl_phys;
SYSCTL_ULONG(_machdep, OID_AUTO, efi_systbl, CTLFLAG_RD,
    &efi_systbl_phys, 0, "UEFI System Table physical address");

static int
sysctl_hw_physmem(SYSCTL_HANDLER_ARGS)
{
	u_long pmem = ctob(physmem);

	return (sysctl_handle_long(oidp, &pmem, 0, req));
}

SYSCTL_PROC(_hw, HW_PHYSMEM, physmem, CTLTYPE_ULONG | CTLFLAG_RD,
    0, 0, sysctl_hw_physmem, "LU",
    "Total system memory in bytes (number of pages * page size)");
SYSCTL_LONG(_hw, OID_AUTO, availpages, CTLFLAG_RD, &physmem, 0,
    "Usable physical memory in pages");

volatile cpumask_t stopped_cpus;

/*
 * Dummy variable used by _get_mycpu() to force the compiler to
 * generate a memory reference.  On arm64, TPIDR_EL1 is used for
 * per-CPU data, but the inline assembly needs a memory clobber.
 */
int __mycpu__dummy;

static caddr_t preload_kmdp;

static void
preload_initkmdp(void)
{
	caddr_t curp, lname;
	u_int32_t *hdr;
	int next;

	preload_kmdp = NULL;
	if (preload_metadata == NULL)
		return;

	curp = preload_metadata;
	lname = NULL;
	for (;;) {
		hdr = (u_int32_t *)curp;
		if (hdr[0] == 0 && hdr[1] == 0)
			break;
		if (hdr[0] == MODINFO_NAME)
			lname = curp;
		if (hdr[0] == MODINFO_TYPE &&
		    (md_strcmp("elf kernel", curp + sizeof(u_int32_t) * 2) == 0 ||
		    md_strcmp("elf64 kernel", curp + sizeof(u_int32_t) * 2) == 0)) {
			preload_kmdp = lname;
			return;
		}
		next = sizeof(u_int32_t) * 2 + hdr[1];
		next = roundup(next, sizeof(u_long));
		curp += next;
	}
}

static uintptr_t
md_fetch_uintptr(caddr_t mdp, int info)
{
	uintptr_t *ptr;

	ptr = (uintptr_t *)preload_search_info(mdp, MODINFO_METADATA | info);
	return (ptr == NULL) ? 0 : *ptr;
}

static void *
md_fetch_ptr(caddr_t mdp, int info)
{
	return preload_search_info(mdp, MODINFO_METADATA | info);
}

static int
md_fetch_int(caddr_t mdp, int info)
{
	int *ptr;

	ptr = (int *)preload_search_info(mdp, MODINFO_METADATA | info);
	return (ptr == NULL) ? 0 : *ptr;
}

struct fb_info efi_fb_info;

int
probe_efi_fb(int early)
{
	const struct efi_fb *fb;
	uint32_t mask, depth;
	uint64_t stride;

	if (efi_fb_info.vaddr != 0)
		return (0);
	fb = md_fetch_ptr(preload_kmdp, MODINFOMD_EFI_FB);
	if (fb == NULL || fb->fb_addr == 0 || fb->fb_width == 0 ||
	    fb->fb_height == 0 || fb->fb_height > UINT16_MAX ||
	    fb->fb_stride < fb->fb_width)
		return (ENXIO);

	mask = fb->fb_mask_red | fb->fb_mask_green | fb->fb_mask_blue |
	    fb->fb_mask_reserved;
	depth = fls(mask);
	if (depth != 24 && depth != 32)
		return (ENXIO);
	stride = (uint64_t)fb->fb_stride * (depth / 8);
	if (stride > UINT16_MAX || stride * fb->fb_height > fb->fb_size)
		return (ENXIO);

	efi_fb_info.paddr = fb->fb_addr;
	efi_fb_info.width = fb->fb_width;
	efi_fb_info.height = fb->fb_height;
	efi_fb_info.depth = depth;
	efi_fb_info.stride = stride;
	efi_fb_info.is_vga_boot_display = 1;
	if (!early) {
		efi_fb_info.vaddr = (vm_offset_t)pmap_mapdev(fb->fb_addr,
		    stride * fb->fb_height);
		if (efi_fb_info.vaddr == 0)
			return (ENOMEM);
	}
	return (0);
}

static void
uart_putc(char ch)
{
	*uart_base = (u_int32_t)(unsigned char)ch;
}

static void
uart_puts(const char *str)
{
	while (*str != '\0') {
		uart_putc(*str++);
	}
}

static void
uart_puthex(u_int64_t value)
{
	const char *hex = "0123456789abcdef";
	int shift;

	for (shift = 60; shift >= 0; shift -= 4)
		uart_putc(hex[(value >> shift) & 0xf]);
}

static uintptr_t
roundup_uintptr(uintptr_t value, uintptr_t align)
{
	return (value + align - 1) & ~(align - 1);
}

static void
dump_modulep_headers(const char *label, uintptr_t modulep)
{
	u_int32_t *hdr;
	uintptr_t next;
	int i;

	hdr = (u_int32_t *)modulep;

	uart_puts("[arm64] ");
	uart_puts(label);
	uart_puts(" header: ");
	for (i = 0; i < 4; i++) {
		uart_puthex(hdr[0]);
		uart_putc(' ');
		uart_puthex(hdr[1]);
		uart_putc(' ');
		next = sizeof(u_int32_t) * 2 + hdr[1];
		next = roundup_uintptr(next, sizeof(uintptr_t));
		hdr = (u_int32_t *)((uintptr_t)hdr + next);
	}
	uart_puts("\r\n");

}

static void
parse_modulep(uintptr_t modulep)
{
	u_int32_t *hdr;
	uintptr_t next;
	const char *name;
	uintptr_t kernend;

	dump_modulep_headers("modulep", modulep);

	hdr = (u_int32_t *)modulep;
	kernend = 0;

	hdr = (u_int32_t *)modulep;

	for (;;) {
		if (hdr[0] == modinfo_end && hdr[1] == modinfo_end)
			break;
		if (hdr[0] == modinfo_name) {
			name = (const char *)(hdr + 2);
			uart_puts("[arm64] module: ");
			uart_puts(name);
			uart_puts("\r\n");
		} else if (hdr[0] == (modinfo_metadata | modinfomd_kernend)) {
			kernend = *(uintptr_t *)(hdr + 2);
		}
		next = sizeof(u_int32_t) * 2 + hdr[1];
		next = roundup_uintptr(next, sizeof(uintptr_t));
		hdr = (u_int32_t *)((uintptr_t)hdr + next);
	}

	if (kernend != 0) {
		uart_puts("[arm64] kernend=0x");
		uart_puthex((u_int64_t)kernend);
		uart_puts("\r\n");
		arm64_kernend = kernend;  /* Save for later use */
	}
}

static enum psci_conduit psci_conduit;

uint64_t
initarm(uintptr_t modulep)
{
	const struct acpi_table_madt *madt;
	int timer_irq, serial_irq, cpu_count;
	vm_paddr_t serial_base;

	boot_modulep = modulep;

	/* modulep is already accessible through the initial TTBR1 mapping. */
	preload_metadata = (caddr_t)modulep;
	preload_bootstrap_relocate(0);
	preload_initkmdp();
	serial_base = preload_kmdp == NULL ? 0 :
	    md_fetch_uintptr(preload_kmdp, MODINFOMD_PL011_BASE);
	if (serial_base == 0 || (serial_base & 3) ||
	    serial_base > ARM64_BOOT_PA_END - (PL011_ICR + sizeof(uint32_t))) {
		/* No usable console for reporting a bad loader handoff. */
		for (;;)
			__asm __volatile("wfe");
	}
	arm64_map_boot_uart(serial_base);
	uart_puts("\033[2J\033[H");
	uart_puts("[arm64] initarm: modulep(VA)=0x");
	uart_puthex((u_int64_t)modulep);
	uart_puts("\r\n");
	parse_modulep(modulep);

	boothowto = md_fetch_int(preload_kmdp, MODINFOMD_HOWTO);
	if (boothowto & RB_VERBOSE)
		bootverbose = 1;
	kern_envp = (char *)md_fetch_uintptr(preload_kmdp, MODINFOMD_ENVP);
	efi_systbl_phys = md_fetch_uintptr(preload_kmdp, MODINFOMD_FW_HANDLE);
	struct efi_map_header *efihdr =
	    (struct efi_map_header *)md_fetch_ptr(preload_kmdp, MODINFOMD_EFI_MAP);

	uart_puts("[arm64] boothowto=0x");
	uart_puthex((u_int64_t)boothowto);
	uart_puts("\r\n");
	uart_puts("[arm64] kern_envp=0x");
	uart_puthex((u_int64_t)kern_envp);
	uart_puts("\r\n");
	uart_puts("[arm64] efi_systbl=0x");
	uart_puthex((u_int64_t)efi_systbl_phys);
	uart_puts("\r\n");

	if (efihdr != NULL && efihdr->descriptor_size >= sizeof(struct efi_md) &&
	    efihdr->memory_size % efihdr->descriptor_size == 0) {
		u_int64_t count = efihdr->memory_size / efihdr->descriptor_size;
		uart_puts("[arm64] efi_map entries=");
		uart_puthex(count);
		uart_puts("\r\n");
		u_int64_t usable = 0;
		u_int64_t efisz = (sizeof(*efihdr) + 0xf) & ~0xf;
		u_int8_t *desc = (u_int8_t *)efihdr + efisz;
		for (u_int64_t i = 0; i < count; i++) {
			struct efi_md *md = (struct efi_md *)(void *)desc;
			if (md->md_type == EFI_MD_TYPE_FREE) {
				usable += md->md_pages;
				if (arm64_physmem_count < ARM64_MAX_PHYSMEM_RANGES) {
					struct arm64_phys_range *range =
					    &arm64_physmem[arm64_physmem_count++];
					range->start = md->md_phys;
					range->end = md->md_phys +
					    (md->md_pages * 4096);
				}
			}
			desc += efihdr->descriptor_size;
		}
		uart_puts("[arm64] efi_map usable_pages=");
		uart_puthex(usable);
		uart_puts("\r\n");

		/*
		 * Set physmem to the number of usable pages.
		 * This is used by init_param2() to scale various
		 * kernel parameters (maxproc, maxfiles, etc.)
		 */
		physmem = usable;

		uart_puts("[arm64] physmem ranges=");
		uart_puthex((u_int64_t)arm64_physmem_count);
		uart_puts("\r\n");
		for (int i = 0; i < arm64_physmem_count; i++) {
			uart_puts("[arm64] physmem[");
			uart_puthex((u_int64_t)i);
			uart_puts("] 0x");
			uart_puthex(arm64_physmem[i].start);
			uart_puts("-0x");
			uart_puthex(arm64_physmem[i].end);
			uart_puts("\r\n");
		}

		/*
		 * Populate phys_avail[] for vm_page_startup().
		 * This array defines the physical memory available for
		 * page allocation. It must be terminated by a zero entry.
		 */
		for (int i = 0; i < arm64_physmem_count && i < 15; i++) {
			phys_avail[i].phys_beg = arm64_physmem[i].start;
			phys_avail[i].phys_end = arm64_physmem[i].end;
			phys_avail[i].flags = 0;
			phys_avail[i].affinity = 0;
		}
		/* Terminate the array */
		phys_avail[arm64_physmem_count < 15 ? arm64_physmem_count : 15].phys_beg = 0;
		phys_avail[arm64_physmem_count < 15 ? arm64_physmem_count : 15].phys_end = 0;

		arm64_pmap_bootstrap(arm64_physmem, arm64_physmem_count, efihdr);

		/*
		 * arm64_pmap_bootstrap() built the kernel page tables (the
		 * DMAP and the new TTBR1 tables) from pages taken off the
		 * start of the largest range.  Take them out of phys_avail[]
		 * too, or the VM system hands them out as free pages and
		 * the page tables get overwritten.
		 */
		for (int i = 0; phys_avail[i].phys_end != 0; i++) {
			if (phys_avail[i].phys_beg <= arm64_boot_alloc_base &&
			    arm64_boot_alloc_base < phys_avail[i].phys_end) {
				phys_avail[i].phys_beg =
				    round_page(arm64_boot_alloc_next);
				break;
			}
		}

		arm64_ttbr1_switch();

		/*
		 * Initialize globaldata and thread0 before calling cninit().
		 * The token subsystem requires curthread (accessed via x18
		 * register on arm64) to be valid.
		 */
		uart_puts("[arm64] setting up globaldata\r\n");
		arm64_init_globaldata();

		/*
		 * Initialize the console before we print anything out via
		 * kprintf(). The PL011 driver will probe and register as
		 * the console. Prior to this, we use uart_puts() for early
		 * output.
		 */
		uart_puts("[arm64] calling cninit()\r\n");
#ifdef PL011
		if (!PHYS_IN_DMAP(serial_base) ||
		    dmap_phys_max - serial_base < PL011_ICR + sizeof(uint32_t) ||
		    arm64_wb_bytes(efihdr, serial_base, PL011_ICR + sizeof(uint32_t))) {
			uart_puts("[arm64] PL011 outside Device DMAP\r\n");
			for (;;)
				__asm __volatile("wfe");
		}
		pl011_configure(serial_base, -1);
#endif
		cninit();
		uart_puts("[arm64] cninit() done\r\n");

		/*
		 * Test kprintf() - this should go through the console
		 * framework now.
		 */
		kprintf("\nDragonFly/arm64 kernel started!\n");
		kprintf("Console initialized via PL011 driver.\n");
		madt = arm64_acpi_scan_tables(efihdr, &timer_irq, &serial_base,
		    &serial_irq, &psci_conduit);
#ifdef PL011
		if (serial_base == 0)
			panic("PL011: missing SPCR console base");
		if ((serial_base & 3) || !PHYS_IN_DMAP(serial_base) ||
		    dmap_phys_max - serial_base < PL011_ICR + sizeof(uint32_t))
			panic("PL011: invalid SPCR console base %#lx", serial_base);
		pl011_configure(serial_base, serial_irq);
		kprintf("PL011: SPCR base=%#lx irq=%d\n", serial_base, serial_irq);
#endif

		/*
		 * Initialize basic tunables (hz, stathz, etc.).
		 * This must be after kern_envp is set since TUNABLE_*
		 * macros access it.
		 *
		 * Set ncpus = 1 before init_param1() - the malloc subsystem
		 * depends on ncpus being set, and many MALLOC_DEFINE types
		 * use M_TEMP during their init which requires ncpus != 0.
		 */
		ncpus = 1;
		ncpus_fit = 1;
		init_param1();
		kprintf("init_param1() done, hz=%d\n", hz);

		/*
		 * Complete globaldata initialization now that basic
		 * tunables are set. This sets up:
		 * - MI globaldata (systimerq, cpumask, lwkt queues)
		 * - Idle thread for CPU 0
		 * - proc0, lwp0, thread0 linkage
		 */
		arm64_gdinit_full();

		/*
		 * Bootstrap the pmap module.
		 * This initializes kernel_pmap's page table pointers and
		 * protection codes before any VM operations that need
		 * pmap_enter() or pmap_kenter().
		 */
		pmap_bootstrap();

		/*
		 * Initialize the GIC (interrupt controller).
		 * This must be done after DMAP is set up (gic_init uses PHYS_TO_DMAP)
		 * and before timer SYSINIT runs (timer enables its IRQ in the GIC).
		 */
		cpu_count = gic_init(madt, timer_irq, arm64_mpidr);
		naps = psci_conduit == PSCI_NONE ? 0 : cpu_count - 1;
		for (int cpu = 0; cpu < cpu_count; ++cpu)
			kprintf("SMP: MADT CPU%d MPIDR=0x%lx\n", cpu,
			    arm64_mpidr[cpu]);

		/*
		 * Initialize kernel virtual address space parameters.
		 * These are used by kmem_init() during VM initialization.
		 *
		 * KvaStart/KvaEnd define the full kernel VA range.
		 * virtual_start/virtual_end define the available KVA for
		 * dynamic allocations (after kernel text/data/bss).
		 *
		 * For now, use a simple 1GB KVA range starting after KERNBASE.
		 * The kernel is loaded at ~0xffffff8040000000 (KERNBASE + 1GB),
		 * so we start virtual_start after kernend.
		 */
		KvaStart = VM_MIN_KERNEL_ADDRESS;
		KvaEnd = VM_MAX_KERNEL_ADDRESS;
		KvaSize = KvaEnd - KvaStart;

		/*
		 * virtual_start begins after the kernel image.
		 * Use arm64_kernend which is the VA of the end of the kernel
		 * as reported by the loader. This is already a high VA.
		 *
		 * Round up to page boundary for safety.
		 */
		if (arm64_kernend != 0) {
			virtual_start = (arm64_kernend + PAGE_MASK) & ~PAGE_MASK;
		} else {
			/* Fallback if kernend wasn't found */
			virtual_start = KERNBASE + 0x1000000;  /* KERNBASE + 16MB */
		}
		virtual_end = VM_MAX_KERNEL_ADDRESS;

		/* No secondary KVA range for now */
		virtual2_start = 0;
		virtual2_end = 0;

		kprintf("KvaStart=0x%lx KvaEnd=0x%lx KvaSize=0x%lx\n",
		    (unsigned long)KvaStart, (unsigned long)KvaEnd,
		    (unsigned long)KvaSize);
		kprintf("virtual_start=0x%lx virtual_end=0x%lx\n",
		    (unsigned long)virtual_start, (unsigned long)virtual_end);

		/*
		 * kernel_vm_end tracks the end of kernel VA allocations.
		 * Start it at virtual_start; it will grow as pmap_growkernel()
		 * is called.
		 */
		kernel_vm_end = virtual_start;

		/*
		 * Initialize parameters that depend on the amount of
		 * physical memory (maxproc, maxfiles, nbuf, etc.)
		 */
		init_param2(physmem);
		kprintf("init_param2() done, physmem=%ld pages (%ld MB)\n",
		    physmem, (physmem * PAGE_SIZE) / (1024 * 1024));

		/*
		 * Initialize the message buffer for kprintf output.
		 * Use a static buffer for early boot. The buffer will
		 * be properly allocated from VM later during boot.
		 */
		msgbufinit(arm64_msgbuf, ARM64_EARLY_MSGBUF_SIZE);
		kprintf("msgbufinit() done\n");
	} else {
		uart_puts("[arm64] no efi map\r\n");
	}

	/*
	 * Return the kernel stack pointer for locore.s to use
	 * before calling mi_startup(). This follows the x86_64
	 * pattern from hammer_time().
	 */
	kprintf("initarm: returning SP=%p (td_pcb)\n", thread0.td_pcb);
	return ((uint64_t)thread0.td_pcb);
}

void
smp_sniff(void)
{
}

void
smp_invltlb(void)
{
	__asm __volatile("dsb ishst; tlbi vmalle1is; dsb ish; isb" ::: "memory");
}

void
arm64_stop_cpu(void)
{
	int cpu = mycpuid;

	ATOMIC_CPUMASK_ORBIT(stopped_cpus, cpu);
	while (CPUMASK_TESTBIT(stopped_cpus, cpu))
		cpu_pause();
	cpu_mfence();
}

int
stop_cpus(cpumask_t map)
{
	int cpu;

	CPUMASK_ANDMASK(map, smp_active_mask);
	CPUMASK_NANDBIT(map, mycpuid);
	CPUMASK_NANDMASK(map, stopped_cpus);
	for (cpu = 0; cpu < ncpus; ++cpu) {
		if (CPUMASK_TESTBIT(map, cpu))
			gic_send_ipi(cpu, GIC_SGI_STOP);
	}
	while (CPUMASK_TESTNZERO(map)) {
		CPUMASK_NANDMASK(map, stopped_cpus);
		cpu_pause();
	}
	return (1);
}

int
restart_cpus(cpumask_t map)
{
	ATOMIC_CPUMASK_NANDMASK(stopped_cpus, map);
	return (1);
}

void
cpu_send_ipiq(int cpu)
{
	cpu_send_ipiq_passive(cpu);
}

int
cpu_send_ipiq_passive(int cpu)
{
	if ((unsigned)cpu >= (unsigned)ncpus ||
	    !CPUMASK_TESTBIT(smp_active_mask, cpu))
		return (0);
	gic_send_ipi(cpu, GIC_SGI_IPIQ);
	return (1);
}

void
cpu_sniff(int dcpu)
{
}

cpumask_t smp_active_mask = CPUMASK_INITIALIZER_ONLYONE;

static struct mdglobaldata *arm64_gd[GIC_MAX_CPUS] = { &arm64_gd0 };

struct globaldata *
globaldata_find(int cpu)
{
	if ((unsigned)cpu >= GIC_MAX_CPUS || arm64_gd[cpu] == NULL)
		return (NULL);
	return (&arm64_gd[cpu]->mi);
}

/*
 * Assembly routines for context switching (defined in swtch.S).
 * These implement the LWKT context switching for arm64.
 *
 * Note: cpu_lwkt_switch() and cpu_heavy_switch() are declared in sys/proc.h
 */
extern void cpu_idle_restore(void);
extern void cpu_kthread_restore(void);

/*
 * cpu_gdinit - Initialize machine-dependent portions of globaldata.
 *
 * This is called after mi_gdinit() to set up the idle thread for each CPU.
 * For CPU 0, curthread is already set to thread0.
 * For other CPUs, curthread will be set to
 * the idle thread.
 *
 * Note: the idlethread's cpl is 0
 *
 * WARNING! Called from early boot, 'mycpu' may not work yet.
 */
void
cpu_gdinit(struct mdglobaldata *gd, int cpu)
{
	if (cpu)
		gd->mi.gd_curthread = &gd->mi.gd_idlethread;

	lwkt_init_thread(&gd->mi.gd_idlethread,
			gd->gd_prvspace->idlestack,
			sizeof(gd->gd_prvspace->idlestack),
			0, &gd->mi);
	lwkt_set_comm(&gd->mi.gd_idlethread, "idle_%d", cpu);
	gd->mi.gd_idlethread.td_switch = cpu_lwkt_switch;

	/*
	 * Set up the idle thread's stack so that when we switch to it,
	 * the 'ret' instruction pops cpu_idle_restore and jumps to it.
	 * This is a one-time bootstrap into the idle loop.
	 */
	gd->mi.gd_idlethread.td_sp -= 16;
	*(void **)gd->mi.gd_idlethread.td_sp = cpu_idle_restore;
}

/*
 * cpu_vmspace_alloc - allocate machine-dependent vmspace structures
 */
void
cpu_vmspace_alloc(struct vmspace *vm __unused)
{
}

/*
 * cpu_vmspace_free - free machine-dependent vmspace structures
 */
void
cpu_vmspace_free(struct vmspace *vm __unused)
{
}

/*
 * fls - find last set bit
 *
 * Returns the position of the most significant bit set, or 0 if no bits set.
 */
int
fls(int mask)
{
	int bit;

	if (mask == 0)
		return (0);
	for (bit = 1; mask != 1; bit++)
		mask = (unsigned int)mask >> 1;
	return (bit);
}

/*
 * VM page dump variables - used for crash dumps
 */
uint64_t *vm_page_dump;
vm_offset_t vm_page_dump_size;

#if NEFIRT == 0
void
inittodr(time_t base)
{
	struct timespec ts = { .tv_sec = base };

	if (base > 0)
		set_timeofday(&ts);
}

void
resettodr(void)
{
}
#endif

/*
 * procfs register access stubs
 */
int
procfs_read_regs(struct lwp *lp __unused, struct reg *regs __unused)
{
	return (EOPNOTSUPP);
}

int
procfs_write_regs(struct lwp *lp __unused, struct reg *regs __unused)
{
	return (EOPNOTSUPP);
}

int
procfs_read_fpregs(struct lwp *lp __unused, struct fpreg *fpregs __unused)
{
	return (EOPNOTSUPP);
}

int
procfs_write_fpregs(struct lwp *lp __unused, struct fpreg *fpregs __unused)
{
	return (EOPNOTSUPP);
}

int
procfs_read_dbregs(struct lwp *lp __unused, struct dbreg *dbregs __unused)
{
	return (EOPNOTSUPP);
}

int
procfs_write_dbregs(struct lwp *lp __unused, struct dbreg *dbregs __unused)
{
	return (EOPNOTSUPP);
}

/*
 * Vkernel stubs - these are called from generic vm_vmspace.c but
 * vkernel is not implemented on arm64. Return errors/do nothing.
 */
int
cpu_sanitize_frame(struct trapframe *frame __unused)
{
	return (ENOSYS);
}

void
cpu_vkernel_trap(struct trapframe *frame __unused, int error __unused)
{
}

void
set_vkernel_fp(struct trapframe *frame __unused)
{
}

/*
 * splz - run the interrupts deferred while in a critical section
 */
void
splz(void)
{
	gic_splz();
}

static void
arm64_set_softint(u_int pending)
{
	struct mdglobaldata *gd = mdcpu;

	atomic_set_int(&gd->gd_spending, pending);
	atomic_set_int(&gd->mi.gd_reqflags, RQF_INTPEND);
}

void
setsofttq(void)
{
	arm64_set_softint(SWI_TQ_PENDING);
}

void
setsoftcambio(void)
{
	arm64_set_softint(SWI_CAMBIO_PENDING);
}

/*
 * MachIntrABI - machine interrupt ABI
 *
 * Interrupt sources are GIC interrupt numbers; the GIC masks and unmasks
 * them.  GICv2m delivers MSI and MSI-X as SPIs.
 */
static void machintr_stub_legacy_intr_config(int intr __unused,
    enum intr_trigger trig __unused, enum intr_polarity pola __unused) {}
static int machintr_stub_legacy_intr_cpuid(int intr __unused) { return 0; }

static int
arm64_find_irq(int irq, enum intr_trigger trig __unused,
    enum intr_polarity pola __unused)
{
	/* ACPI GSIs use the GIC interrupt ID directly. */
	return (irq >= GIC_FIRST_SPI && irq < GIC_MAX_IRQS ? irq : -1);
}

static void machintr_stub_finalize(void) {}
static void machintr_stub_cleanup(void) {}
static void machintr_stub_setdefault(void) {}
static void machintr_stub_stabilize(void) {}
static void machintr_stub_initmap(void) {}
static void machintr_stub_rman_setup(struct rman *rm __unused) {}

struct machintr_abi MachIntrABI = {
	.type = MACHINTR_GENERIC,
	.intr_disable = gic_disable_irq,
	.intr_enable = gic_enable_irq,
	.intr_setup = gic_intr_setup,
	.intr_teardown = gic_intr_teardown,
	.legacy_intr_config = machintr_stub_legacy_intr_config,
	.legacy_intr_cpuid = machintr_stub_legacy_intr_cpuid,
	.legacy_intr_find = arm64_find_irq,
	.legacy_intr_find_bygsi = arm64_find_irq,
	.msi_alloc = gic_msi_alloc,
	.msi_release = gic_msi_release,
	.msi_map = gic_msi_map,
	.msix_alloc = gic_msix_alloc,
	.msix_release = gic_msix_release,
	.finalize = machintr_stub_finalize,
	.cleanup = machintr_stub_cleanup,
	.setdefault = machintr_stub_setdefault,
	.stabilize = machintr_stub_stabilize,
	.initmap = machintr_stub_initmap,
	.rman_setup = machintr_stub_rman_setup,
};

/*
 * Kernel message buffer pointer
 */
struct msgbuf *msgbufp;

/*
 * ffs - find first set bit (LSB)
 *
 * Returns the position of the least significant bit set (1-indexed),
 * or 0 if no bits are set.
 */
int
ffs(int mask)
{
	int bit;

	if (mask == 0)
		return (0);
	for (bit = 1; (mask & 1) == 0; bit++)
		mask = (unsigned int)mask >> 1;
	return (bit);
}

/*
 * ptrace_single_step - enable single-stepping for ptrace
 */
int
ptrace_single_step(struct lwp *lp __unused)
{
	return (EOPNOTSUPP);
}

int
procfs_sstep(struct lwp *lp)
{
	return (ptrace_single_step(lp));
}

/*
 * flsl - find last set bit (long version)
 *
 * Returns the position of the most significant bit set (1-indexed),
 * or 0 if no bits are set.
 */
int
flsl(long mask)
{
	int bit;

	if (mask == 0)
		return (0);
	for (bit = 1; mask != 1; bit++)
		mask = (unsigned long)mask >> 1;
	return (bit);
}

/*
 * tsc_oneus_approx - approximate number of TSC ticks per microsecond.
 *
 * Used for crude spin delays. The actual tsc_frequency is set by
 * generic_timer.c during boot, so this is just a reasonable default.
 */
tsc_uclock_t tsc_oneus_approx = 1;

/*
 * DELAY - spin-wait for specified number of microseconds
 */
void
DELAY(int usec)
{
	volatile int i;

	/* Very rough delay - needs proper timer implementation */
	while (usec-- > 0) {
		for (i = 0; i < 100; i++)
			;
	}
}

#define PSCI_CPU_ON64		0xc4000003
#define PSCI_SYSTEM_OFF		0x84000008
#define PSCI_SYSTEM_RESET	0x84000009

static int
psci_call(uint32_t function, uint64_t target, uint64_t entry, uint64_t context)
{
	register uint64_t x0 __asm("x0") = function;
	register uint64_t x1 __asm("x1") = target;
	register uint64_t x2 __asm("x2") = entry;
	register uint64_t x3 __asm("x3") = context;

#define PSCI_ARGS "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3)
#define PSCI_CLOBBERS "x4", "x5", "x6", "x7", "x8", \
	"x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory"
	if (psci_conduit == PSCI_HVC)
		__asm __volatile("hvc #0" : PSCI_ARGS :: PSCI_CLOBBERS);
	else
		__asm __volatile("smc #0" : PSCI_ARGS :: PSCI_CLOBBERS);
#undef PSCI_CLOBBERS
#undef PSCI_ARGS
	return ((int32_t)x0);
}

static void
psci_poweroff(void *arg, int howto)
{
	if (howto & RB_POWEROFF)
		kprintf("PSCI: SYSTEM_OFF returned %d\n",
		    psci_call(PSCI_SYSTEM_OFF, 0, 0, 0));
}

static void
psci_init(void *arg)
{
	if (psci_conduit != PSCI_NONE)
		EVENTHANDLER_REGISTER(shutdown_final, psci_poweroff, NULL,
		    SHUTDOWN_PRI_LAST);
}
SYSINIT(psci, SI_BOOT2_MACHDEP, SI_ORDER_ANY, psci_init, NULL);

void
cpu_reset(void)
{
	if (psci_conduit != PSCI_NONE)
		kprintf("PSCI: SYSTEM_RESET returned %d\n",
		    psci_call(PSCI_SYSTEM_RESET, 0, 0, 0));
	cpu_halt_forever();
}

/*
 * Shutdown the CPU as much as possible
 */
void
cpu_halt_forever(void)
{
	for (;;)
		cpu_halt();
}

/*
 * Crash dump support stubs
 */
void
md_dumpsys(struct dumperinfo *di __unused)
{
}

/*
 * savectx is now implemented in swtch.S
 */

/*
 * I/O privilege level stubs (x86-specific concept)
 * On ARM64 these are no-ops.
 */
int
cpu_set_iopl(void)
{
	return (0);
}

int
cpu_clr_iopl(void)
{
	return (0);
}

/*
 * kvm_access_check - check kernel memory access (stub)
 */
int
kvm_access_check(vm_offset_t saddr __unused, vm_offset_t eaddr __unused,
    int prot __unused)
{
	return (0);	/* Allow access for now */
}

/*
 * Physical address of a user address of the current process, or -1.
 * (The copy and word access functions are in copyinout.S.)
 */
vm_paddr_t
uservtophys(vm_offset_t va)
{
	struct lwp *lp = curthread->td_lwp;
	vm_paddr_t pa;

	if (lp == NULL || va >= VM_MAX_USER_ADDRESS)
		return ((vm_paddr_t)-1);
	pa = pmap_extract(vmspace_pmap(lp->lwp_vmspace), va, NULL);
	return (pa != 0 ? pa : (vm_paddr_t)-1);
}

/*
 * Thread/CPU support stubs
 */
void
cpu_set_thread_handler(thread_t td, void (*rfunc)(void), void *func, void *arg)
{
	/*
	 * Set up the PCB for cpu_kthread_restore():
	 *   pcb_x19 = argument to thread function
	 *   pcb_x20 = return function (called when thread func returns)
	 *   pcb_lr  = thread function to call
	 */
	td->td_pcb->pcb_x19 = (register_t)arg;
	td->td_pcb->pcb_x20 = (register_t)rfunc;
	td->td_pcb->pcb_lr = (register_t)func;

	/*
	 * Set the switch function for this thread.
	 */
	td->td_switch = cpu_lwkt_switch;

	/*
	 * Push cpu_kthread_restore onto the stack. ARM64 requires 16-byte
	 * stack alignment, so we push 16 bytes (address + padding).
	 * When cpu_lwkt_switch() switches to this thread, it will 'ret'
	 * to cpu_kthread_restore.
	 */
	td->td_sp -= 16;
	*(void **)td->td_sp = cpu_kthread_restore;
}

void
cpu_smp_stopped(void)
{
}

/*
 * cpu_lwkt_switch and cpu_heavy_switch are now implemented in swtch.s
 */

/*
 * cpu_idle - idle loop for the idle thread
 *
 * This is called from cpu_idle_restore in swtch.s after the idle thread
 * is bootstrapped.  We loop forever, switching to other threads when
 * work is available.
 *
 * For ARM64, we use WFE (Wait For Event) instruction to put the core
 * into a low power state while waiting for interrupts or events.
 */
void
cpu_idle(void)
{
	globaldata_t gd = mycpu;
	struct thread *td __debugvar = gd->gd_curthread;

	crit_exit();
	KKASSERT(td->td_critcount == 0);

	for (;;) {
		/*
		 * See if there are any LWKTs ready to go.
		 */
		lwkt_switch();

		/*
		 * If nothing to do, wait for an event/interrupt.
		 * On ARM64 we use WFE instruction.
		 * Interrupts must be enabled before WFE.
		 */
		cpu_enable_intr();
		__asm __volatile("wfe" ::: "memory");
	}
}

extern void mpentry(void);
static u_int arm64_started;
static u_int arm64_release;
static u_int arm64_ready;

static void
arm64_start_aps(void *dummy __unused)
{
	struct mdglobaldata *gd;
	cpumask_t all;
	size_t size;
	vm_paddr_t entry;
	uint64_t deadline;
	int cpu, error;

	entry = arm64_kern_physbase + ((uintptr_t)mpentry - ARM64_KERNBASE);
	for (cpu = 1; cpu <= naps; ++cpu) {
		gd = (void *)kmem_alloc3(kernel_map, sizeof(*gd),
		    VM_SUBSYS_GD, KM_CPU(cpu));
		bzero(gd, sizeof(*gd));
		gd->gd_prvspace = (void *)kmem_alloc3(kernel_map,
		    sizeof(*gd->gd_prvspace), VM_SUBSYS_GD, KM_CPU(cpu));
		arm64_gd[cpu] = gd;
		mi_gdinit(&gd->mi, cpu);
		cpu_gdinit(gd, cpu);

		/* Start one AP at a time and wait for its high-VA entry. */
		__asm __volatile("dsb sy" ::: "memory");
		error = psci_call(PSCI_CPU_ON64, arm64_mpidr[cpu], entry,
		    (uintptr_t)gd);
		if (error) {
			kprintf("SMP: CPU%d PSCI CPU_ON failed: %d\n",
			    cpu, error);
			CPUMASK_NANDBIT(usched_global_cpumask, cpu);
			arm64_gd[cpu] = NULL;
			break;
		}
		deadline = arm64_read_cntvct() + 2ULL * arm64_read_cntfrq();
		while (atomic_load_acq_int(&arm64_started) != (u_int)cpu) {
			if (arm64_read_cntvct() >= deadline)
				panic("SMP: CPU%d startup timed out", cpu);
			cpu_pause();
		}
		kprintf("SMP: CPU%d started\n", cpu);
	}

	ncpus = cpu;
	naps = ncpus - 1;
	ncpus_fit = 1 << fls(ncpus - 1);
	ncpus_fit_mask = ncpus_fit - 1;
	malloc_reinit_ncpus();

	CPUMASK_ASSBMASK(all, ncpus);
	size = sizeof(struct lwkt_ipiq) * ncpus;
	for (cpu = 0; cpu < ncpus; ++cpu) {
		gd = arm64_gd[cpu];
		gd->mi.gd_other_cpus = all;
		CPUMASK_NANDBIT(gd->mi.gd_other_cpus, cpu);
		gd->mi.gd_ipiq = (void *)kmem_alloc3(kernel_map, size,
		    VM_SUBSYS_IPIQ, KM_CPU(cpu));
		bzero(gd->mi.gd_ipiq, size);
		arc4_init_pcpu(cpu);
	}
}
SYSINIT(startaps, SI_BOOT2_START_APS, SI_ORDER_FIRST, arm64_start_aps, NULL);

void
ap_init(void)
{
	gic_init_cpu();
	atomic_store_rel_int(&arm64_started, mycpuid);
	while (atomic_load_acq_int(&arm64_release) == 0)
		cpu_pause();

	/* The idle thread remains in its initial critical section. */
	cpu_enable_intr();
	ATOMIC_CPUMASK_ORBIT(smp_active_mask, mycpuid);
	while (atomic_load_acq_int(&arm64_release) == 1)
		cpu_pause();

	initclocks_pcpu();
	atomic_swap_int(&mycpu->gd_npoll, 0);
	lwkt_process_ipiq();
	atomic_add_int(&arm64_ready, 1);
}

static void
arm64_finish_smp(void *dummy __unused)
{
	atomic_store_rel_int(&arm64_release, 1);
	while (atomic_load_acq_long(&CPUMASK_LOWMASK(smp_active_mask)) !=
	    (1UL << ncpus) - 1)
		cpu_pause();
	atomic_store_rel_int(&arm64_release, 2);
	while (atomic_load_acq_int(&arm64_ready) != (u_int)naps)
		cpu_pause();
	kprintf("SMP: %d CPUs active (mask=%#lx)\n", ncpus,
	    CPUMASK_LOWMASK(smp_active_mask));
}
SYSINIT(finishsmp, SI_BOOT2_FINISH_SMP, SI_ORDER_FIRST, arm64_finish_smp, NULL);

/*
 * Syscall stubs
 */
int
sys_sysarch(struct sysmsg *sysmsg __unused,
    const struct sysarch_args *uap __unused)
{
	return (EOPNOTSUPP);
}

/*
 * Interrupt/timer support stubs
 */
int
cpu_interrupt_running(struct thread *td __unused)
{
	return (0);
}

void
setdelayed(void)
{
}

/*
 * exec_setregs - set registers for new process after exec
 */
void
exec_setregs(u_long entry, u_long stack, u_long ps_strings)
{
	struct thread *td = curthread;
	struct lwp *lp = td->td_lwp;
	struct pcb *pcb = td->td_pcb;
	struct trapframe *regs = lp->lwp_md.md_regs;

	/*
	 * Start at the entry point in EL0 with interrupts enabled, the
	 * stack 16-byte aligned, x0 pointing at argc as on FreeBSD and
	 * x1 at ps_strings.
	 */
	bzero(regs, sizeof(*regs));
	regs->tf_elr = entry;
	regs->tf_sp = stack & ~0xFUL;
	regs->tf_x[0] = stack;
	regs->tf_x[1] = ps_strings;
	regs->tf_spsr = PSR_M_EL0t;

	pcb->pcb_flags &= ~PCB_SINGLE_STEP;

	/*
	 * x0 is the new program's argument pointer: tell arm64_syscall()
	 * not to store execve(2)'s return value over it.
	 */
	pcb->pcb_flags |= PCB_EXECED;

	/*
	 * No TLS area yet, and clear FP/SIMD state.  The registers are
	 * live while the thread runs (the pcb copy is only used while it
	 * is switched out).
	 */
	crit_enter();
	td->td_tls.tls_base = NULL;
	td->td_tls.tls_size = 0;
	pcb->pcb_tpidr_el0 = 0;
	__asm __volatile("msr tpidr_el0, xzr");
	fpu_zero();
	crit_exit();
}

/*
 * LWP support functions
 */

/*
 * A new lwp of lwp_create(2): cpu_fork() gave it a copy of the creating
 * thread's trapframe; it starts instead at lwp_func(lwp_arg) on
 * lwp_stack, rounded down to the 16 bytes the ABI wants for sp, as
 * x86_64's does.  A NULL link register and frame pointer end the call
 * chain (returning from lwp_func faults), and it enters user mode
 * through generic_lwp_return(), not fork_return(), which would set the
 * fork(2) return values in x0 and x1.
 */
int
cpu_prepare_lwp(struct lwp *lp, struct lwp_params *params)
{
	struct trapframe *regs = lp->lwp_md.md_regs;

	regs->tf_elr = (register_t)params->lwp_func;
	regs->tf_sp = (register_t)params->lwp_stack & ~0xFUL;
	regs->tf_x[0] = (register_t)params->lwp_arg;
	regs->tf_x[29] = 0;
	regs->tf_lr = 0;

	cpu_set_fork_handler(lp,
	    (void (*)(void *, struct trapframe *))generic_lwp_return, lp);
	return (0);
}

/*
 * cpu_startup - Initialize VM submaps and buffer cache.
 *
 * This function is called via SYSINIT at SI_BOOT2_START_CPU to set up:
 * - Buffer header array (buf)
 * - Swap buffer arrays (swbuf_mem, swbuf_kva)
 * - VM submaps: clean_map, buffer_map, pager_map
 *
 * Based on sys/platform/pc64/x86_64/machdep.c cpu_startup().
 */
static void
cpu_startup(void *dummy __unused)
{
	caddr_t v;
	vm_size_t size = 0;
	vm_offset_t firstaddr;

	/*
	 * Print kernel version.
	 */
	kprintf("%s", version);

	/*
	 * Print memory information.
	 */
	kprintf("real memory  = %ju (%ju MB)\n",
		(intmax_t)ptoa(physmem),
		(intmax_t)ptoa(physmem) / 1024 / 1024);

	/*
	 * Display physical memory chunks when bootverbose.
	 */
	if (bootverbose) {
		int indx;

		kprintf("Physical memory chunk(s):\n");
		for (indx = 0; phys_avail[indx].phys_end != 0; ++indx) {
			vm_paddr_t size1;

			size1 = phys_avail[indx].phys_end -
				phys_avail[indx].phys_beg;

			kprintf("0x%08jx - 0x%08jx, %ju bytes (%ju pages)\n",
				(intmax_t)phys_avail[indx].phys_beg,
				(intmax_t)phys_avail[indx].phys_end - 1,
				(intmax_t)size1,
				(intmax_t)(size1 / PAGE_SIZE));
		}
	}

	/*
	 * Allocate space for system data structures.
	 *
	 * Make two passes.  The first pass calculates how much memory is
	 * needed and allocates it.  The second pass assigns virtual
	 * addresses to the various data structures.
	 */
	firstaddr = 0;
again:
	v = (caddr_t)firstaddr;

#define	valloc(name, type, num) \
	    (name) = (type *)v; v = (caddr_t)((name)+(num))
#define	valloclim(name, type, num, lim) \
	    (name) = (type *)v; v = (caddr_t)((lim) = ((name)+(num)))

	/*
	 * Calculate nbuf such that maxbufspace uses approximately 1/20
	 * of physical memory by default, with a minimum of 50 buffers.
	 *
	 * The calculation is made after discounting 128MB.
	 *
	 * NOTE: maxbufspace is (nbuf * NBUFCALCSIZE) (NBUFCALCSIZE ~= 16KB).
	 *       nbuf = (kbytes / factor) would cover all of memory.
	 */
	if (nbuf == 0) {
		long factor = NBUFCALCSIZE / 1024;		/* KB/nbuf */
		long kbytes = physmem * (PAGE_SIZE / 1024);	/* physmem */

		nbuf = 50;
		if (kbytes > 128 * 1024)
			nbuf += (kbytes - 128 * 1024) / (factor * 20);
		if (maxbcache && nbuf > maxbcache / NBUFCALCSIZE)
			nbuf = maxbcache / NBUFCALCSIZE;
		if ((size_t)nbuf * sizeof(struct buf) > MAXBUFSTRUCTSIZE) {
			kprintf("Warning: nbuf capped at %ld due to the "
				"reasonability limit\n", nbuf);
			nbuf = MAXBUFSTRUCTSIZE / sizeof(struct buf);
		}
	}

	/*
	 * Do not allow the buffer_map to use more than 50% of available
	 * physical-equivalent memory.  Since the VM pages which back
	 * individual buffers are typically wired, having too many bufs
	 * can prevent the system from paging properly.
	 */
	if (nbuf > physmem * PAGE_SIZE / (NBUFCALCSIZE * 2)) {
		nbuf = physmem * PAGE_SIZE / (NBUFCALCSIZE * 2);
		kprintf("Warning: nbufs capped at %ld due to physmem\n", nbuf);
	}

	nswbuf_mem = lmax(lmin(nbuf / 32, 512), 8);
#ifdef NSWBUF_MIN
	if (nswbuf_mem < NSWBUF_MIN)
		nswbuf_mem = NSWBUF_MIN;
#endif
	nswbuf_kva = lmax(lmin(nbuf / 4, 512), 16);
#ifdef NSWBUF_MIN
	if (nswbuf_kva < NSWBUF_MIN)
		nswbuf_kva = NSWBUF_MIN;
#endif

	valloc(swbuf_mem, struct buf, nswbuf_mem);
	valloc(swbuf_kva, struct buf, nswbuf_kva);
	valloc(buf, struct buf, nbuf);

	/*
	 * End of first pass, size has been calculated so allocate memory
	 */
	if (firstaddr == 0) {
		size = (vm_size_t)(v - firstaddr);
		firstaddr = kmem_alloc(kernel_map, round_page(size),
				       VM_SUBSYS_BUF);
		if (firstaddr == 0)
			panic("startup: no room for tables");
		goto again;
	}

	/*
	 * End of second pass, addresses have been assigned
	 */
	if ((vm_size_t)(v - firstaddr) != size)
		panic("startup: table size inconsistency");

#undef valloc
#undef valloclim

	/*
	 * Create VM submaps for the buffer cache and pager.
	 *
	 * On 64-bit systems we always reserve maximal allocations for
	 * buffer cache buffers and there are no fragmentation issues,
	 * so the KVA segment does not have to be excessively oversized.
	 */
	kmem_suballoc(kernel_map, clean_map, &clean_sva, &clean_eva,
		      ((vm_offset_t)(nbuf + 16) * MAXBSIZE) +
		      ((nswbuf_mem + nswbuf_kva) * MAXPHYS) + pager_map_size);
	kmem_suballoc(clean_map, buffer_map, &buffer_sva, &buffer_eva,
		      ((vm_offset_t)(nbuf + 16) * MAXBSIZE));
	buffer_map->system_map = 1;
	kmem_suballoc(clean_map, pager_map, &pager_sva, &pager_eva,
		      ((vm_offset_t)(nswbuf_mem + nswbuf_kva) * MAXPHYS) +
		      pager_map_size);
	pager_map->system_map = 1;

	kprintf("avail memory = %ju (%ju MB)\n",
		(uintmax_t)ptoa(vmstats.v_free_count + vmstats.v_dma_pages),
		(uintmax_t)ptoa(vmstats.v_free_count + vmstats.v_dma_pages) /
		1024 / 1024);
}

SYSINIT(cpu, SI_BOOT2_START_CPU, SI_ORDER_FIRST, cpu_startup, NULL);

/*
 * 128-bit division support for compiler
 * GCC generates calls to this for 128-bit integer division.
 * This is a minimal stub - real implementation would need full division.
 */
typedef unsigned __int128 uint128_t;

uint128_t __udivti3(uint128_t a, uint128_t b);

uint128_t
__udivti3(uint128_t a, uint128_t b)
{
	/* Minimal stub - will fail for large values */
	if (b == 0)
		panic("__udivti3: division by zero");
	if (b == 1)
		return a;
	/* Very slow fallback for small divisors */
	uint128_t result = 0;
	while (a >= b) {
		a -= b;
		result++;
	}
	return result;
}
