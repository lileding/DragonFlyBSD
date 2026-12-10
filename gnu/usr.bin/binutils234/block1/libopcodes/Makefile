.include "../Makefile.block1"

LIB=		opcodes
INTERNALLIB=	true

CONTRIBDIR=	${SRCDIR}/opcodes
.PATH:		${CONTRIBDIR}

CFLAGS+=		-I${.OBJDIR}
FLAGS_GROUPS=		assy
.if ${TARGET_ARCH:U${MACHINE_ARCH}} == "aarch64"
CFLAGS+=		-I${SRCDIR}/bfd
assy_FLAGS=		-DARCH_aarch64
SRCS=	aarch64-asm.c aarch64-dis.c aarch64-opc.c \
	aarch64-asm-2.c aarch64-dis-2.c aarch64-opc-2.c \
	dis-buf.c dis-init.c disassemble.c
.elif ${TARGET_ARCH:U${MACHINE_ARCH}} == "riscv64"
CFLAGS+=		-I${SRCDIR}/bfd
assy_FLAGS=		-DARCH_riscv
SRCS=	riscv-dis.c riscv-opc.c dis-buf.c dis-init.c disassemble.c
.else
assy_FLAGS=		-DARCH_i386 -DARCH_iamcu -DARCH_l1om -DARCH_k1om

SRCS=	i386-dis.c i386-opc.c dis-buf.c dis-init.c disassemble.c

.endif
assy_FLAGS_FILES=	disassemble.c

${SRCS}: bfd.h

CLEANFILES=	bfd.h

.include <bsd.lib.mk>
