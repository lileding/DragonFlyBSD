PROG=	mount_virtiofs
SRCS=	mount_virtiofs.c
MAN=	mount_virtiofs.8

CFLAGS+=	-I${.CURDIR}/../../sys -Werror

DPADD=	${LIBUTIL}
LDADD=	-lutil

.include <bsd.prog.mk>
