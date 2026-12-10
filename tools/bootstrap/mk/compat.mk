# mtree and install resolve accounts against the target's passwd and group files.
FLAGS_GROUPS+=	accounts
accounts_FLAGS_FILES=	pwcache.c getid.c
accounts_FLAGS=	-I${MTREE} -DHAVE_NETDB_H -include ${BOOTSTRAP}/compat/pwcache.h
COMPAT_SRCS=	${accounts_FLAGS_FILES}

# Search libc first because mtree has an unrelated hash.c.
.PATH: ${SRCTOP}/lib/libc/gen ${MTREE}

# The in-tree lorder and tsort are not available at stage zero.
${LIBDFCOMPAT}: ${COMPAT_SRCS:R:S/$/.no/}
	${NXAR} rcs ${.TARGET} ${.ALLSRC}

.for file in ${COMPAT_SRCS:R}
.sinclude "${file}.d"
.endfor
