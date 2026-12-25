KMOD=   virtio
MFILES= kern/bus_if.m kern/device_if.m
MFILES+= dev/virtual/virtio/virtio/virtio_bus_if.m
MFILES+= dev/virtual/virtio/virtio/virtio_if.m

SRCS=   virtio.c virtqueue.c
SRCS+= virtio_bus_if.h virtio_bus_if.c virtio_if.h virtio_if.c
SRCS+= device_if.h bus_if.h

.include <bsd.kmod.mk>
