# Validate existing artifacts without rebuilding world or overwriting images.
_tests=		${.CURDIR}/tools/bootstrap/tests
_dfmake=	${OBJTREE}/bootstrap${.CURDIR}/bin/dfmake
# Each test starts its own make with a specific target and environment.
_test=		cd ${.CURDIR} && env -u MAKEFLAGS -u MFLAGS sh

bootstrap-check: .PHONY
.for test in cli entry bmake host-cache host-tools bootstrap-tools
	${_test} ${_tests}/test-${test}.sh
.endfor

toolchain-check: .PHONY
.if ${TARGET_ARCH} == "aarch64"
	${_test} ${_tests}/test-arch.sh ${_dfmake}
.elif ${TARGET_ARCH} == "riscv64"
	${_test} ${_tests}/test-riscv64-tools.sh ${CTOOLSDEST}
.else
	${_test} ${_tests}/test-cross-tools.sh ${_dfmake}
.endif

world-check: .PHONY
.if ${TARGET_ARCH} == "aarch64"
	${_test} ${_tests}/test-aarch64-world.sh ${CTOOLSDEST} ${WORLDDEST}
.elif ${TARGET_ARCH} == "riscv64"
	${_test} ${_tests}/test-riscv64-world.sh ${CTOOLSDEST} ${WORLDDEST}
.else
.for test in host-commands stage-flags cross-tools nx world-generators
	${_test} ${_tests}/test-${test}.sh ${_dfmake}
.endfor
.endif

kernel-check: .PHONY
.if ${TARGET_ARCH} == "aarch64"
.for conf in ${KERNCONF}
	${CTOOLSDEST}/usr/bin/readelf -h ${KRNLOBJDIR}/${conf}/kernel.stripped | grep -q 'Machine:.*AArch64'
.endfor
.else
	${_test} ${_tests}/test-config.sh ${BTOOLSDEST}/usr/sbin/config
	${_test} ${_tests}/test-kernels.sh ${_dfmake}
.endif

image-check: .PHONY
	${_test} ${_tests}/test-metalog.sh ${_image_bin}/install
	${_test} ${_tests}/test-install-image.sh ${_image_bin}/install ${_image_bin}/makefs
.if ${TARGET_ARCH} == "aarch64" || ${TARGET_ARCH} == "riscv64"
.if ${TARGET_ARCH} == "aarch64" && exists(${IMAGEDIR}/uefi.img)
	${_test} ${_tests}/test-uefi-image.sh ${_dfmake} ${IMAGEDIR} ${KRNLOBJDIR} ${TARGET_ARCH}
.endif
.if ${TARGET_ARCH} != "aarch64" || exists(${IMAGEDIR}/world.img) || !exists(${IMAGEDIR}/uefi.img)
	${_test} ${_tests}/test-raw-image.sh ${IMAGEDIR} ${TARGET_ARCH}
.endif
.else
	${_test} ${_tests}/check-images.sh ${_dfmake} ${IMAGEDIR}
.endif
