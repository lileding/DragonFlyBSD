.PATH: ${.CURDIR}/../../lib/libc/gen
SRCS+=		pwcache.c
PWCACHE_HEADER:=	${.PARSEDIR}/pwcache.h
CFLAGS+=	-DEMBED_LIB_SRC -include ${PWCACHE_HEADER}
MKDEP+=		-include ${PWCACHE_HEADER}
