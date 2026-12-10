#include <sys/syscall.h>
#include <machine/asm.h>

#define PSEUDO(x)				\
	ENTRY(__sys_ ## x);			\
	WEAK_REFERENCE(__sys_ ## x, _ ## x);	\
	mov x8, SYS_ ## x;			\
	svc #0;					\
	b.cc 1f;				\
	b __cerror;				\
1:	ret;					\
	END(__sys_ ## x)

#define RSYSCALL(x)				\
	PSEUDO(x);				\
	WEAK_REFERENCE(__sys_ ## x, x)
