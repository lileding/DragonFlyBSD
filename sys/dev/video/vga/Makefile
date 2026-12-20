KMOD=	vga_switcheroo
SRCS=	vga_switcheroo.c
SRCS+=	opt_ddb.h device_if.h bus_if.h pci_if.h

KCFLAGS+= -I${SYSDIR}/dev/drm/native/include
KCFLAGS+= -I${SYSDIR}/dev/drm/compat-openbsd/include
KCFLAGS+= -I${SYSDIR}/dev/drm/compat-linux/include
KCFLAGS+= -I${SYSDIR}/dev/drm/imported/include
KCFLAGS+= -I${SYSDIR}/dev/drm/imported/include/uapi

.include <bsd.kmod.mk>
