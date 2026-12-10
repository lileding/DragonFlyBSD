#include <sys/syscall.h>
#include <machine/asm.h>

#define PSEUDO(x)				\
	ENTRY(__sys_ ## x);			\
	WEAK_REFERENCE(__sys_ ## x, _ ## x);	\
	li t0, SYS_ ## x;			\
	ecall;					\
	beqz t0, 1f;				\
	tail __cerror;				\
1:	ret;					\
	END(__sys_ ## x)

#define RSYSCALL(x)				\
	PSEUDO(x);				\
	WEAK_REFERENCE(__sys_ ## x, x)
