KMOD=	virtio_fs

MFILES=	kern/bus_if.m kern/device_if.m
MFILES+=	dev/virtual/virtio/virtio/virtio_bus_if.m
MFILES+=	dev/virtual/virtio/virtio/virtio_if.m

SRCS=	virtio_fs.c virtiofs_abi.c virtiofs_vfsops.c
SRCS+=	virtio_bus_if.h virtio_if.h
SRCS+=	bus_if.h device_if.h

.include <bsd.kmod.mk>
