# rvn - Ravenports bootstrap stub

PROG=	rvn
SRCS=	rvn.c
MAN=

DPADD=	${LIBARCHIVE} ${LIBFETCH}
LDADD=	-larchive -lfetch

.if defined(NOSHARED) && ${NOSHARED:tl} != "no"
DPADD+=	${LIBSSL} ${LIBCRYPTO} ${LIBZ}
LDADD+=	-lprivate_ssl -lprivate_crypto -lz
LDFLAGS+=	${PRIVATELIB_LDFLAGS}
.endif

.include <bsd.prog.mk>
