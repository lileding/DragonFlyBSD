/* SPDX-License-Identifier: BSD-2-Clause */
/* Identical guest page tables for libnvmm translation and kernel fetch. */
#define TABLE_GPA 0x1000
#define CODE_GPA  0x5000
#define WALK_NX   (1ULL << 63)

enum paging_mode { FLAT, LEGACY, PSE, PAE, PAE_LARGE, LONG_MODE, LARGE, HUGE };

static const struct {
	enum paging_mode mode;
	uint64_t leaf;
	uint64_t next;
	uint64_t efer;
	uint64_t cr4;
	unsigned dpl;
	unsigned bytes;
} walks[] = {
	{ FLAT,      0, 0, 0, 0, 0, 4 },
	{ LEGACY,    3, 3, 0, 0, 0, 4 },
	{ PSE,       0, 0, 0, 0, 0, 4 },
	{ PAE,       3, 3, 0, 0, 0, 4 },
	{ PAE_LARGE, 0, 0, 0, 0, 0, 4 },
	{ LONG_MODE, 3, 3, 0, 0, 0, 4 },
	{ LARGE,     0, 0, 0, 0, 0, 4 },
	{ HUGE,      0, 0, 0, 0, 0, 4 },
	{ LEGACY,    3, 0, 0, 0, 0, 2 },
	{ PAE,       3, 3 | WALK_NX, EFER_NXE, 0, 0, 2 },
	{ LONG_MODE, 3, 3 | WALK_NX, EFER_NXE, 0, 0, 2 },
	{ LONG_MODE, 0, 3, 0, 0, 0, 0 },
	{ LONG_MODE, 3, 3, 0, 0, 3, 0 },
	{ LONG_MODE, 7, 7, 0, 0, 3, 4 },
	{ LONG_MODE, 7, 7, 0, CR4_SMEP, 0, 0 },
	{ LONG_MODE, 7, 7, 0, CR4_SMAP, 0, 4 },
	{ LONG_MODE, 3 | WALK_NX, 3, 0, 0, 0, 0 },
};

/* Pages 1..4 contain the tables, pages 5 and 6 contain the instruction. */
static void
setup_walk(unsigned i, struct nvmm_vcpu_state *s, void **pages)
{
	uint32_t *pd32 = pages[1], *pt32 = pages[2];
	uint64_t *pml4 = pages[1], *pdpt = pages[2];
	uint64_t *pd = pages[3], *pt = pages[4];
	enum paging_mode mode = walks[i].mode;

	for (unsigned n = 1; n <= 4; n++)
		memset(pages[n], 0, PAGE_SIZE);
	memset(s, 0, sizeof(*s));
	if (mode == FLAT)
		return;
	s->crs[NVMM_X64_CR_CR0] = CR0_PG | CR0_PE;
	s->crs[NVMM_X64_CR_CR3] = TABLE_GPA;
	s->segs[NVMM_X64_SEG_SS].attrib.dpl = walks[i].dpl;
	if (mode == LEGACY || mode == PSE) {
		s->crs[NVMM_X64_CR_CR4] = CR4_PSE;
		pd32[0] = mode == PSE ? 0x83 : 0x2007;
		pt32[5] = CODE_GPA | walks[i].leaf;
		pt32[6] = (CODE_GPA + PAGE_SIZE) | walks[i].next;
		return;
	}
	s->crs[NVMM_X64_CR_CR4] = CR4_PAE | walks[i].cr4;
	s->msrs[NVMM_X64_MSR_EFER] = walks[i].efer;
	if (mode == PAE || mode == PAE_LARGE) {
		/* The PAE root need only be 32-byte aligned. */
		s->crs[NVMM_X64_CR_CR3] += PAGE_SIZE - 32;
		pml4[(PAGE_SIZE - 32) / 8] = 0x3001;
	} else {
		s->msrs[NVMM_X64_MSR_EFER] |= EFER_LMA;
		pml4[0] = 0x2007;
		pdpt[0] = mode == HUGE ? 0x83 : 0x3007;
	}
	pd[0] = (mode == PAE_LARGE || mode == LARGE) ? 0x83 : 0x4007;
	pt[5] = CODE_GPA | walks[i].leaf;
	pt[6] = (CODE_GPA + PAGE_SIZE) | walks[i].next;
}
