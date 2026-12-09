# $FreeBSD: src/usr.sbin/btxld/Makefile,v 1.3.2.1 2001/04/25 12:09:21 ru Exp $

PROG=	btxld
SRCS=	btxld.c elfh.c

WARNS?=	3

# hint for pc32/Makefile.inc
__no_pc32_defines=

.if ${.MAKE.OS} == "Darwin"
COMPAT=		${.CURDIR}/../../../../tools/bootstrap/compat
CFLAGS+=	-I${COMPAT}/btxld -include stdint.h -include ${COMPAT}/darwin.h
MKDEP+=		-include stdint.h -include ${COMPAT}/darwin.h
.endif

.include <bsd.hostprog.mk>
