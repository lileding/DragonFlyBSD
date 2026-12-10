#include <machine/asm.h>
#include <sys/syscall.h>

/* The lock primitives consume the raw error without setting errno. */
ENTRY(_umtx_sleep_err)
	li	t0, SYS_umtx_sleep
	ecall
	ret
END(_umtx_sleep_err)

ENTRY(_umtx_wakeup_err)
	li	t0, SYS_umtx_wakeup
	ecall
	ret
END(_umtx_wakeup_err)

	.section .note.GNU-stack,"",@progbits
