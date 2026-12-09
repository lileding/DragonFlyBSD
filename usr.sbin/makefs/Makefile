#	$FreeBSD: head/usr.sbin/makefs/Makefile 332844 2018-04-20 22:23:38Z emaste $

PROG=	makefs

.if defined(BOOTSTRAPPING) && ${.MAKE.OS} == "Darwin"
SRCS=		ffs.c makefs.c walk.c efun.c strsuftoll.c
.PATH: ${.CURDIR}/../../lib/libutil ${.CURDIR}/../../lib/libc/stdlib
.include "../../tools/bootstrap/compat/pwcache.mk"
MAKEFS_COMPAT=		${.CURDIR}/../../tools/bootstrap/compat/makefs
# Select the DragonFly UFS1 layout in the imported FFS sources.
CFLAGS+=	-D__DragonFly__ -DFFS_BOOTSTRAP -DBOOTSTRAPPING
CFLAGS+=	-I${MAKEFS_COMPAT} -include ${MAKEFS_COMPAT}/libutil.h
MKDEP+=		-include ${MAKEFS_COMPAT}/libutil.h
LDADD+=		-lutil
.else
SRCS=	cd9660.c \
	ffs.c \
	hammer2.c \
	makefs.c \
	msdos.c \
	mtree.c \
	walk.c
.endif
MAN=	makefs.8

WARNS?=	2

CFLAGS+=-I${.CURDIR} # -g

.include "${.CURDIR}/ffs/Makefile.inc"
.if !defined(MAKEFS_COMPAT)
.include "${.CURDIR}/cd9660/Makefile.inc"
.include "${.CURDIR}/msdos/Makefile.inc"
.include "${.CURDIR}/hammer2/Makefile.inc"
.endif

CFLAGS+=-DHAVE_NBTOOL_CONFIG_H=0
CFLAGS+=-DHAVE_NETDB_H=1
CFLAGS+=-DHAVE_STRUCT_STAT_BIRTHTIME=0
CFLAGS+=-DHAVE_STRUCT_STAT_ST_FLAGS=1
CFLAGS+=-DHAVE_STRUCT_STAT_ST_MTIMENSEC=0
CFLAGS+=-DHAVE_STRUCT_STATVFS_F_IOSIZE=0

.PATH: ${.CURDIR}/../mtree
CFLAGS+=-I${.CURDIR}/../mtree
SRCS+=	getid.c misc.c pack_dev.c spec.c stat_flags.c

.if !defined(MAKEFS_COMPAT)
DPADD=	${LIBUTIL} ${LIBSBUF}
LDADD=	-lutil -lsbuf
.endif

#.if ${MK_TESTS} != "no"
#SUBDIR+=	tests
#.endif

.include <bsd.prog.mk>
