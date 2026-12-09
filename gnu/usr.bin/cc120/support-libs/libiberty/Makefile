GCC_NO_PATH=	yes
GCC_NO_LIBS=	yes
LOCAL_CONFIG=	yes
.include "../Makefile.inc"
.include "Makefile.src"

LIB=		iberty
INTERNALLIB=	YES

.if defined(BOOTSTRAPPING) && ${.MAKE.OS} == "Darwin"
.PATH: ${DF.SRCTOP}/tools/bootstrap/compat
SRCS+=		setproctitle.c
.endif

.include <bsd.lib.mk>
