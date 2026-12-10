#include <machine/asm.h>
#include <sys/syscall.h>

/* The lock primitives consume the raw error without setting errno. */
ENTRY(_umtx_sleep_err)
	mov	x8, SYS_umtx_sleep
	svc	#0
	ret
END(_umtx_sleep_err)

ENTRY(_umtx_wakeup_err)
	mov	x8, SYS_umtx_wakeup
	svc	#0
	ret
END(_umtx_wakeup_err)

	.section .note.GNU-stack,"",%progbits
