# service manager
#

PROG=	svc
MAN=	svc.8 svcd.8
LINKS=	${BINDIR}/svc ${BINDIR}/svcd
NOSHARED?= yes	# dep on libpthread.so.0 in /sbin

SRCS=	svc.c svcd.c subs.c remote.c execute.c jailfs.c

DPADD=	${LIBUTIL} ${LIBCRYPT}
LDADD=	-lutil -lcrypt

.include <bsd.prog.mk>
