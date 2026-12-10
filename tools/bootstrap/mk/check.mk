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
	${_test} ${_tests}/test-cross-tools.sh ${_dfmake}

world-check: .PHONY
.for test in host-commands stage-flags cross-tools nx world-generators
	${_test} ${_tests}/test-${test}.sh ${_dfmake}
.endfor

kernel-check: .PHONY
	${_test} ${_tests}/test-config.sh ${BTOOLSDEST}/usr/sbin/config
	${_test} ${_tests}/test-kernels.sh ${_dfmake}

image-check: .PHONY
	${_test} ${_tests}/check-images.sh ${_dfmake} ${IMAGEDIR}
