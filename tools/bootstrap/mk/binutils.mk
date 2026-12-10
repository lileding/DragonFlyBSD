# Both hosts use DragonFly's BFD targets without its procfs types.
.if ${.CURDIR:T} == "libbfd"
CFLAGS+=	-I${_toolchain}/libbfd
.elif ${.CURDIR:T} == "ld"
CFLAGS+=	-I${_bootstrap}/compat -DHAVE_DECL_STPCPY=1
.endif
