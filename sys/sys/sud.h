/*
 * Copyright (c) 2026 DragonFly BSD Compat Project.
 * All rights reserved.
 *
 * Userspace Syscall User Dispatch (SUD) interface for DragonFly BSD.
 */

#ifndef _SYS_SUD_H_
#define _SYS_SUD_H_

#include <sys/types.h>
#include <sys/ioccom.h>

#define SUD_VERSION		3
#define SUD_MAX_RANGES		16

#define SUD_FLAG_CHECK_GS_SELECTOR	(1U << 0)
#define SUD_FLAG_INHERIT_FORK		(1U << 1)
#define SUD_FLAG_EXCLUDE_RANGES		(1U << 2)
#define SUD_FLAG_PER_LWP_STACK		(1U << 3)

struct sud_range {
	uint64_t start;		/* inclusive guest RIP start */
	uint64_t end;		/* exclusive guest RIP end */
};

/*
 * Register frame pushed onto the host trampoline stack (128 bytes, 16B aligned).
 */
struct sud_uframe {
	uint64_t rax;		/* 0x00: syscall number in, return value out */
	uint64_t rdi;		/* 0x08: arg0 */
	uint64_t rsi;		/* 0x10: arg1 */
	uint64_t rdx;		/* 0x18: arg2 */
	uint64_t r10;		/* 0x20: arg3 (captured from tf_rcx) */
	uint64_t r8;		/* 0x28: arg4 */
	uint64_t r9;		/* 0x30: arg5 */
	uint64_t rip;		/* 0x38: guest return RIP */
	uint64_t rsp;		/* 0x40: guest RSP */
	uint64_t rflags;	/* 0x48: guest RFLAGS */
	uint64_t rbx;		/* 0x50 */
	uint64_t rbp;		/* 0x58 */
	uint64_t r12;		/* 0x60 */
	uint64_t r13;		/* 0x68 */
	uint64_t r14;		/* 0x70 */
	uint64_t r15;		/* 0x78 */
};

struct sud_config {
	uint64_t handler_rip;		/* userspace trampoline entry */
	uint64_t fallback_stack;	/* used when pcb_gsbase == 0 */
	uint64_t stack_offset;		/* %gs offset for uint64_t host_rsp */
	uint64_t selector_offset;	/* %gs offset for uint8_t in_translator */
	uint32_t flags;
	uint32_t nranges;
	struct sud_range ranges[SUD_MAX_RANGES];
};

#define SUD_IOC_GET_VERSION	_IOR('S', 1, uint32_t)
#define SUD_IOC_ENABLE		_IOW('S', 2, struct sud_config)
#define SUD_IOC_DISABLE		_IO('S', 3)

/*
 * v2 per-thread (LWP) Syscall User Dispatch API (Wine-compatible).
 * Allows arbitrary userspace selector pointers independent of %gs and
 * SIGSYS delivery with full ucontext_t/FPU state.
 */
#define SUD_SI_USER_DISPATCH		2	/* matches Linux SYS_USER_DISPATCH */

#define SUD_SELECTOR_ALLOW		0
#define SUD_SELECTOR_BLOCK		1

/* Per-thread configuration flags (struct sud_thread_config.flags) */
#define SUD_TFLAG_DELIVER_SIGSYS	(1U << 0)
#define SUD_TFLAG_EXCLUDE_RANGES	(1U << 1)
#define SUD_TFLAG_SELECTOR_PTR		(1U << 2)
#define SUD_TFLAG_VALID_MASK		(SUD_TFLAG_DELIVER_SIGSYS | \
					 SUD_TFLAG_EXCLUDE_RANGES | \
					 SUD_TFLAG_SELECTOR_PTR)

struct sud_thread_config {
	uint64_t handler_rip;		/* trampoline (unused if DELIVER_SIGSYS) */
	uint64_t fallback_stack;	/* stack (unused if DELIVER_SIGSYS) */
	uint64_t selector_addr;		/* userspace uint8_t * (independent of %gs) */
	uint32_t flags;
	uint32_t nranges;		/* 0..SUD_MAX_RANGES */
	struct sud_range ranges[SUD_MAX_RANGES];
};

#define SUD_IOC_SET_THREAD		_IOW('S', 4, struct sud_thread_config)
#define SUD_IOC_CLEAR_THREAD		_IO('S', 5)
#define SUD_IOC_SET_STACK		_IOW('S', 6, uint64_t)

#endif /* !_SYS_SUD_H_ */
