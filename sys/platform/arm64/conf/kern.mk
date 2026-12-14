# arm64 platform-specific kernel flags
INLINE_LIMIT?=	8000
# Build modules individually until the full module list is ported.
.if !defined(MODULES_OVERRIDE)
NO_MODULES?=	yes
.endif
.if defined(KMOD)
CFLAGS+=	-fPIC
.endif
# Same as pc64: the kernel sources rely on these at -O2.
CFLAGS+=	-fno-strict-aliasing -fno-strict-overflow
# We generally don't want fpu instructions in the kernel.
CFLAGS+=	-mgeneral-regs-only
# Reserve x18 for pcpu data (per-CPU globaldata pointer)
CFLAGS+=	-ffixed-x18
# Use inline atomics instead of outline atomics to avoid needing
# __aarch64_cas*_acq_rel and __aarch64_ldadd*_acq_rel library functions
CFLAGS+=	-mno-outline-atomics
# The atomics are gcc's __atomic builtins, not asm as on x86_64, and gcc
# 12's -Wstringop-overflow follows them down impossible NULL paths
# (uipc_usrreq.c's unp_setflags()).  Off, as bsd.sys.mk has it for the
# world.
CFLAGS+=	-Wno-stringop-overflow
