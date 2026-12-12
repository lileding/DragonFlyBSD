# $FreeBSD: head/sys/boot/efi/loader/Makefile 296769 2016-03-12 21:44:33Z emaste $

MAN=

MK_SSP=		no

PROG=		loader.sym
INTERNALPROG=
WARNS?=		3

# architecture-specific loader code
SRCS=	autoload.c \
	bootinfo.c \
	conf.c \
	copy.c \
	devicename.c \
	efi_main.c \
	framebuffer.c \
	main.c \
	self_reloc.c \
	smbios.c \
	vers.c

.PATH: ${.CURDIR}/arch/${MACHINE}
# For smbios.c and i386_module.c
.PATH: ${.CURDIR}/../../pc32/libi386
.include "${.CURDIR}/arch/${MACHINE}/Makefile.inc"

.if ${MACHINE_ARCH} == "x86_64"
SRCS+=	i386_module.c
.endif

BOOT_DLOADER=	yes

# DO NOT USE -static, this is a special case
.undef NOSHARED

CFLAGS+=	-I${.CURDIR}
CFLAGS+=	-I${.CURDIR}/arch/${MACHINE}
CFLAGS+=	-I${.CURDIR}/../include
CFLAGS+=	-I${.CURDIR}/../../../../sys/contrib/dev/acpica/source/include
CFLAGS+=	-I${.CURDIR}/../../../../sys
CFLAGS+=	-I${.CURDIR}/../../pc32/libi386
CFLAGS+=	-I${.CURDIR}/../../dloader
CFLAGS+=	-I${.CURDIR}/../../../lib
CFLAGS+=	-DNO_PCI -DEFI

# make buildenv doesn't set DESTDIR, this means LIBSTAND
# will be wrong when crossbuilding.
.if exists(${.OBJDIR}/../../../lib/libstand.a)
LIBSTAND=	${.OBJDIR}/../../../lib/libstand.a
.endif

.if exists(${.OBJDIR}/../../dloader/libdloader.a)
LIBDLOADER=	${.OBJDIR}/../../dloader/libdloader.a
.endif

.if defined(EFI_STAGING_SIZE)
CFLAGS+=	-DEFI_STAGING_SIZE=${EFI_STAGING_SIZE}
.endif

# Always add MI sources
.PATH:		${.CURDIR}/../../common
.include	"${.CURDIR}/../../common/Makefile.inc"
CFLAGS+=	-I${.CURDIR}/../../common

FILES+=	loader.efi
FILESMODE_loader.efi=	${BINMODE}

# The menu, the help and the defaults.  The pc32 loader installs them on
# x86; aarch64 has only this loader.
.if ${MACHINE_ARCH} == "aarch64"
.PATH:		${.CURDIR}/../../dloader
FILES+=	loader.help loader.conf loader-bootp.conf dloader.menu
FILESDIR_loader.conf=	/boot/defaults
FILESDIR_loader-bootp.conf=	/boot/defaults
FILESDIR_dloader.menu=	/boot/defaults
.if !exists(${DESTDIR}/boot/dloader.rc)
FILES+=	${.CURDIR}/../../pc32/loader/dloader.rc
.endif
CLEANFILES+=	loader.help

all: loader.help

loader.help: help.common
	cat ${.ALLSRC} | awk -f ${.CURDIR}/../../common/merge_help.awk > ${.TARGET}
.endif

LDSCRIPT=	${.CURDIR}/arch/${MACHINE}/ldscript.${MACHINE}
LDFLAGS+=	-Wl,-T${LDSCRIPT} -Wl,-Bsymbolic -shared
# This is a shared link, but the loader has no dynamic linker to resolve
# symbols, so fail instead of emitting a PLT/dynamic reference.
LDFLAGS+=	-Wl,-z,defs
# loader.sym never unwinds and .eh_frame_hdr is not copied to loader.efi;
# so skip it.
LDFLAGS+=	-Wl,--no-eh-frame-hdr

CLEANFILES+=	vers.c loader.efi

NEWVERSWHAT=	"EFI loader" ${MACHINE}

vers.c:	${.CURDIR}/../../common/newvers.sh ${.CURDIR}/../../efi/loader/version
	sh ${.CURDIR}/../../common/newvers.sh ${.CURDIR}/version ${NEWVERSWHAT}

NM?=		nm
OBJCOPY?=	objcopy

.if ${MACHINE_ARCH} == "x86_64"
EFI_TARGET=	pei-x86-64
.elif ${MACHINE_ARCH} == "aarch64"
# arm64 uses embedded PE header in start.S, so we output raw binary
EFI_TARGET=	binary
.else
EFI_TARGET=	binary
.endif

all: loader.efi

loader.efi: ${PROG}
	if ${NM} ${.ALLSRC} | grep ' U '; then \
		echo "Undefined symbols in ${.ALLSRC}"; \
		exit 1; \
	fi
	# No "-j .eh_frame", otherwise the loader doesn't run.
	${OBJCOPY} -j .peheader -j .text -j .sdata -j .data \
		-j .dynamic -j .dynsym -j .rel.dyn \
		-j .rela.dyn -j .reloc -j set_Xcommand_set \
		${EFI_GOLD_OBJCOPY_FLAGS} --subsystem efi-app \
		--output-target=${EFI_TARGET} ${.ALLSRC} ${.TARGET}

LIBEFI=		${.OBJDIR}/../libefi/libefi.a

DPADD=		${LIBEFI} ${LIBDLOADER} ${LIBSTAND} ${LDSCRIPT}
LDADD=		${LIBEFI} ${LIBDLOADER} ${LIBSTAND}

.include <bsd.prog.mk>
