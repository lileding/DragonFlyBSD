# Build special version of ncurses for tic(1)
LIB=	tic

# keep at low warns, hostlib
WARNS=	1

ZTIC=	yes
CFLAGS+=	-DDRAGONFLY_NATIVE

ENABLE_WIDEC=	yes

.include "${.CURDIR}/../Makefile.sources"
.if ${.MAKE.OS} == "Darwin"
CFLAGS+=	-include ${.CURDIR}/../../../tools/bootstrap/compat/darwin.h
MKDEP+=		-include ${.CURDIR}/../../../tools/bootstrap/compat/darwin.h
.endif
.include <bsd.hostlib.mk>
