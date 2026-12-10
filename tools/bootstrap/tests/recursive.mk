# Both spellings occur in the DragonFly build.
check: .MAKE
	@make child
	@${MAKE} child
	@MACHINE_ARCH=x86_64 MACHINE_PLATFORM=pc64 WORLDBUILD=1 make world

child:
	@test "${MACHINE_PLATFORM}" = "${.MAKE.OS:tl}"
	@test "${HOST_BINUTILSVER}" = system
	@test "${MAKEOBJDIRPREFIX}" = "${.CURDIR}/obj"
	@test "${.MAKE.DF.VERSION}" != ""
	@test "${CC}" = "${HOST_CC}"

world:
	@test "${MACHINE_ARCH}" = x86_64
	@test "${MACHINE_PLATFORM}" = pc64
	@test "${CC}" = cc
	@test "${CXX}" = c++
	@printf "int main() { return 0; }\n" | ${NXCXX} ${NXLDFLAGS} -x c++ - -o host-cxx.nx
	@./host-cxx.nx
	@printf 'int main(void) { return 0; }\n' | ${NXCC} ${NXLDFLAGS} -x c - -o host.nx
	@./host.nx
