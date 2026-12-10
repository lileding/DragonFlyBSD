CMAPS+=	${.CURDIR}/riscv64/Symbol.map
GDTOASRCS+=	strtorQ.c
MDSRCS+=	machdep_ldisq.c

LDADD+=	-lgcc_pic
