# Bootstrap tools run on the host and produce DragonFly build inputs.
_bootstrap:=	${.PARSEDIR:H}

_host_includes+= -include ${_bootstrap}/compat/btools.h
.if ${_bootstrap_dir} == "usr.bin/localedef"
# Locale data must use DragonFly character classes.
CFLAGS+=	-I${DESTDIR}/usr/include
.elif ${_bootstrap_dir} == "usr.bin/uudecode" || ${_bootstrap_dir} == "usr.bin/uuencode"
LDADD+=		-lresolv
.elif ${_bootstrap_dir} == "usr.sbin/pwd_mkdb"
# Serialize the DragonFly passwd fields using the host's system types.
CFLAGS+=	-I${_bootstrap}/compat/pwd
_host_includes+= -include ${_bootstrap:H:H}/include/pwd.h
.endif

# Use the same compatibility headers for compilation and mkdep.
CFLAGS+=	${_host_includes}
MKDEP+=		${_host_includes}
