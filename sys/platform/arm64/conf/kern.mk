# arm64 platform-specific kernel flags
INLINE_LIMIT?=	8000
CC=		/usr/local/bin/aarch64-none-elf-gcc
LD=		/usr/local/bin/aarch64-none-elf-ld
OBJCOPY=	/usr/local/bin/aarch64-none-elf-objcopy
AS=		/usr/local/bin/aarch64-none-elf-as
CFLAGS+=	-D__DragonFly__
# Same as pc64: the kernel sources rely on these at -O2.
CFLAGS+=	-fno-strict-aliasing -fno-strict-overflow
# We generally don't want fpu instructions in the kernel.
CFLAGS+=	-mgeneral-regs-only
# Reserve x18 for pcpu data (per-CPU globaldata pointer)
CFLAGS+=	-ffixed-x18
# Use inline atomics instead of outline atomics to avoid needing
# __aarch64_cas*_acq_rel and __aarch64_ldadd*_acq_rel library functions
CFLAGS+=	-mno-outline-atomics
