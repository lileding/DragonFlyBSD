CFLAGS+=	-I${.CURDIR}
GCC_NO_INC=	yes
.include "../Makefile.inc"

# Use the POSIX fallback when no CPU-specific implementation is imported.
# see also: ${search_path} in libatomic/Makefile.am
.if ${MACHINE_ARCH} == "x86_64"
.PATH: ${GCCDIR}/libatomic/config/x86
CFLAGS+=	-I${GCCDIR}/libatomic/config/x86
IFUNC_OPTIONS = -mcx16
IFUNC_ALTS_16 = 1 2
libatomic_la_SOURCES += init.c fenv.c
.endif
.PATH: ${GCCDIR}/libatomic/config/posix
.PATH: ${GCCDIR}/libatomic

CFLAGS+=	-I${GCCDIR}/libatomic/config/posix
CFLAGS+=	-I${GCCDIR}/libatomic
VERSION_MAP=	${GCCDIR}/libatomic/libatomic.map

LIB=		atomic
SHLIB_MAJOR=	1

SRCS=	${libatomic_la_SOURCES}
OBJS=	${libatomic_la_LIBADD}

# From libatomic/Makefile.am
libatomic_la_SOURCES += gload.c gstore.c gcas.c gexch.c glfree.c lock.c fence.c flag.c

# From gcc-build/{target}/libatomic/Makefile
SIZEOBJS = load store cas exch fadd fsub fand fior fxor fnand tas
SIZES = 1 2 4 8 16

.for f in ${SIZEOBJS}
. for s in ${SIZES}
libatomic_la_LIBADD+=	${f}_${s}_.o
SRC.${f}_${s}_.o=	${GCCDIR}/libatomic/${f}_n.c
FLAGS.${f}_${s}_.o=	-DN=${s}

.  for alt in ${IFUNC_ALTS_${s}}
libatomic_la_LIBADD+=		${f}_${s}_${alt}_.o
SRC.${f}_${s}_${alt}_.o=	${GCCDIR}/libatomic/${f}_n.c
FLAGS.${f}_${s}_${alt}_.o=	-DN=${s} -DIFUNC_ALT=${alt} ${IFUNC_OPTIONS}
.  endfor
. endfor
.endfor

.include <bsd.lib.mk>
