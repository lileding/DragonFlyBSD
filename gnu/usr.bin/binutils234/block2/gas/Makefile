.include "../../Makefile.inc1"
.include "../Makefile.block2"
.include "${TARGET_ARCH:U${MACHINE_ARCH}}-dragonfly/Makefile"

.PATH: ${SRCDIR}/gas ${SRCDIR}/gas/config

PROG=	as
MFILE=	as${MANPAGEVER}.1
MAN=	${MFILE}
SRCS+=	app.c \
	as.c \
	atof-generic.c \
	compress-debug.c \
	cond.c \
	depend.c \
	dwarf2dbg.c \
	dw2gencfi.c \
	ecoff.c \
	ehopt.c \
	expr.c \
	flonum-copy.c \
	flonum-konst.c \
	flonum-mult.c \
	frags.c \
	hash.c \
	input-file.c \
	input-scrub.c \
	listing.c \
	macro.c \
	messages.c \
	output-file.c \
	read.c \
	remap.c \
	sb.c \
	stabs.c \
	subsegs.c \
	symbols.c \
	write.c

.if ${TARGET_ARCH:U${MACHINE_ARCH}} == "aarch64" && ${CCVER} == "gcc120"
FLAGS.write.o+=	-Wno-error=dangling-pointer
.endif

# only when NEED_LITERAL_POOL
#SRCS+=	literal.c

LDADD=	${STD_LDADD} ${LDADD_OPCODE} -lz

# We need to change CFLAGS, so that not to pick up bulibs's config.h first.
BULIBS_INC:=	# empty

CFLAGS+=	-I${SRCDIR}/gas -I${SRCDIR}/gas/config
CFLAGS+=	-I${.OBJDIR} -I${.CURDIR} -I${SRCDIR}
CFLAGS+=	-I${.CURDIR}/${TARGET_ARCH:U${MACHINE_ARCH}}-dragonfly
CFLAGS+=	${_BULIBS_INC}	# for bfd.h

CFLAGS+=	-DTARGET_ALIAS=\"${TARGET_ALIAS}\"
CFLAGS+=	-DTARGET_CANONICAL=\"${TARGET_CANONICAL}\"
CFLAGS+=	-DTARGET_CPU=\"${TARGET_CPU}\"
CFLAGS+=	-DDEFAULT_ARCH=\"${DEFAULT_ARCH}\"
CFLAGS+=	-DTARGET_OS=\"dragonfly\"
CFLAGS+=	"-DEMULATIONS=${EMULATIONS}"
CFLAGS+=	-DDEFAULT_EMULATION=\"${DEFAULT_EMULATION}\"
CFLAGS+=	-DTE_DragonFly -DHAVE_ERRNO_H

NOSHARED?=	yes

.if defined(IS_PRIMARY)
MLINKS+=	${MFILE} as.1
.endif

.include <bsd.prog.mk>
