KMOD=	nvmm
SRCS=	nvmm.c nvmm_dragonfly.c

.if ${MACHINE_ARCH} == "x86_64"
.PATH:	${.CURDIR}/x86
SRCS+=	nvmm_x86.c
SRCS+=	vmm_vcpu.c vmm_io.c
SRCS+=	vmm_startup.c
SRCS+=	vmm_emul.c
SRCS+=	vmm_pic.c
SRCS+=	vmm_ioapic.c
SRCS+=	vmm_lapic.c
SRCS+=	vmm_machine.c
SRCS+=	vmm_notify.c
SRCS+=	vmm_vmx.c
SRCS+=	vmm_svm_avic.c
SRCS+=	nvmm_x86_svm.c nvmm_x86_svmfunc.S
SRCS+=	nvmm_x86_vmx.c nvmm_x86_vmxfunc.S

nvmm_x86_svmfunc.o nvmm_x86_vmxfunc.o:
	${CC} -c -x assembler-with-cpp -DLOCORE ${CFLAGS:N-flto} ${.IMPSRC}

.if !defined(KERNBUILDDIR)
SRCS+=	bus_if.h device_if.h opt_nfs.h  # required by 'genassym.cf'
SRCS+=	assym.h
assym.h: bus_if.h device_if.h opt_nfs.h
nvmm_x86_svmfunc.o nvmm_x86_vmxfunc.o: assym.h
.endif # !KERNBUILDDIR
.endif

# Help quickly build and test this module alone.
.if !defined(KERNBUILDDIR)
KCFLAGS+=-g -DINVARIANTS
.endif

# Header files are installed by 'include/Makefile'.

CLEANFILES+=	bus_if.h device_if.h opt_nfs.h

# Keep unwind tables out of the kernel module.
COPTS+=	-fno-asynchronous-unwind-tables -fno-unwind-tables

.include <bsd.kmod.mk>

.if ${MACHINE_ARCH} == "x86_64"
vmm_emul.o: ${.CURDIR}/../../../../lib/libnvmm/libnvmm_x86.c
.endif
