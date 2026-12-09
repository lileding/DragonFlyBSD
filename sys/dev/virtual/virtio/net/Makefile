MFILES= kern/bus_if.m kern/device_if.m
MFILES+= dev/virtual/virtio/virtio/virtio_v1_if.m

KMOD=	if_vtnet
SRCS=	if_vtnet.c
SRCS+=	if_vtnet_v1.c
SRCS+=	virtio_v1_if.h
SRCS+=	bus_if.h device_if.h
SRCS+=	opt_ifpoll.h

.include <bsd.kmod.mk>

CFLAGS+=	-DINVARIANTS
