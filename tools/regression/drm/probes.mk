# Run from sys/dev/drm/drm to inherit the exact module ABI and headers.
.include "Makefile"

I915DIR = ${.CURDIR}/../i915
I915FLAGS = -I${I915DIR} -include ${I915DIR}/i915_dfly.h
EXTRA_edu = ${OUT}/i915-mmio.o
EXTRA_probe = ${OUT}/i915-global.o ${OUT}/i915_vm.o ${OUT}/i915-pm.o \
	${OUT}/intel_runtime_pm.o ${OUT}/intel_wakeref.o

.for unit in intel_runtime_pm intel_wakeref
${OUT}/${unit}.o: ${I915DIR}/${unit}.c
	${CC} ${CFLAGS} ${I915FLAGS} -c ${.ALLSRC} -o ${.TARGET}
.endfor
${OUT}/i915-mmio.o: ${TESTDIR}/i915-mmio.c
	${CC} ${CFLAGS} ${I915FLAGS} -c ${.ALLSRC} -o ${.TARGET}

${OUT}/i915-pm.o: ${TESTDIR}/i915-pm.c
	${CC} ${CFLAGS} ${I915FLAGS} -c ${.ALLSRC} -o ${.TARGET}

${OUT}/i915-global.o: ${TESTDIR}/i915-global.c
	${CC} ${CFLAGS} ${I915FLAGS} -c ${.ALLSRC} -o ${.TARGET}

${OUT}/i915_vm.o: ${.CURDIR}/../i915/i915_vm.c
	${CC} ${CFLAGS} -c ${.ALLSRC} -o ${.TARGET}

.for name src in edu pci kms kms-probe ts ttm-sched probe probe prime prime sync sync
probes: ${OUT}/iso/boot/kernel/${name}.ko
${OUT}/iso/boot/kernel/${name}.ko: ${TESTDIR}/${src}.c ${EXTRA_${name}}
	${CC} ${CFLAGS} -I${.CURDIR}/.. -c ${.ALLSRC:[1]} -o ${OUT}/${src}.o
	${CC} -nostdlib -Wl,--build-id=sha1 -Wl,--hash-style=sysv -r -Wl,-d -o ${.TARGET} ${OUT}/${src}.o ${EXTRA_${name}}
.endfor
