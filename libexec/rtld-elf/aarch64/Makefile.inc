# rtld cannot call libgcc helpers before relocation.
CFLAGS+=	-mno-outline-atomics
