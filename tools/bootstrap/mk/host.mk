# Use DragonFly's native object and program rules for stage-zero tools.
BOOTSTRAP:=	${.PARSEDIR:H}
SRCTOP:=	${BOOTSTRAP:H:H}
MTREE=		${SRCTOP}/usr.sbin/mtree
NOOBJ=		yes
.MAKE.MODE=	meta nofilemon curdirok=yes missing-meta=yes

.include "compat.mk"

PROGS=		mtree install crunchide
CFLAGS+=	-MMD -MP

# Directory staging needs neither crypto digests nor DragonFly file flags.
SRCS_mtree=	compare.c crc.c create.c excludes.c misc.c mtree.c spec.c \
		verify.c specspec.c only.c pack_dev.c stat_flags.c
CFLAGS_mtree=	${accounts_FLAGS} -DNO_MD5 -DNO_SHA -DNO_RMD160
LDADD_mtree=	${LIBDFCOMPAT} -lutil

.PATH: ${SRCTOP}/usr.bin/xinstall
SRCS_install=	xinstall.c
CFLAGS_install=	${accounts_FLAGS}
CFLAGS_install+= -include ${BOOTSTRAP}/compat/install_meta.h
LDADD_install=	${LIBDFCOMPAT}
mtree.nx install.nx: ${LIBDFCOMPAT}

.PATH: ${SRCTOP}/usr.bin/crunch/crunchide
SRCS_crunchide=	crunchide.c exec_elf64.c
CFLAGS_crunchide= -I. -DELFSIZE=64 -DNLIST_ELF64 -include ${BOOTSTRAP}/compat/elf.h

.for prog in ${PROGS}
../bin/${prog}: ${prog}.nx
	cp ${.ALLSRC} ${.TARGET}
all: ../bin/${prog}
.endfor

.include <bsd.hostprog.mk>

.for file in ${SRCS:R}
.sinclude "${file}.d"
.endfor
