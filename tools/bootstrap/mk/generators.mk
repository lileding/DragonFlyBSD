# These programs run on the host and generate files for the target.
_compat:=	${.PARSEDIR:H}/compat

.if ${_bootstrap_dir:Mshare/syscons/mapsmk}
_generator_flags=	-I${_compat}/mapsmk
.elif ${_bootstrap_dir:Mlib/libncurses/libtic}
_generator_flags=	-include ${_compat}/btools.h
.elif ${_bootstrap_dir:Mgnu/usr.bin/cc120/cc_tools/*}
_generator_flags=	-I${_host_config}
.endif

# Keep host headers out of target CFLAGS and visible to mkdep.
.if defined(_generator_flags)
CROSS_CFLAGS+=	${_generator_flags}
MKDEP+=		${_generator_flags}
.endif

# lorder runs in a command substitution before NXAR sets its PATH.
.if ${_bootstrap_dir:Mlib/libncurses/libtic} || ${_bootstrap_dir:Mgnu/usr.bin/cc120/cc_tools/*}
NM=		/usr/bin/nm
.export NM
.endif
