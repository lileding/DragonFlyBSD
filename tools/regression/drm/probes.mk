# Run from sys/dev/drm/drm to inherit the exact module ABI and headers.
.include "Makefile"

.for name src in edu pci kms kms-probe ts ttm-sched probe probe prime prime sync sync
probes: ${OUT}/iso/boot/kernel/${name}.ko
${OUT}/iso/boot/kernel/${name}.ko: ${TESTDIR}/${src}.c
	${CC} ${CFLAGS} -I${.CURDIR}/.. -c ${.ALLSRC:[1]} -o ${OUT}/${src}.o
	${CC} -nostdlib -Wl,--build-id=sha1 -Wl,--hash-style=sysv -r -Wl,-d -o ${.TARGET} ${OUT}/${src}.o
.endfor
