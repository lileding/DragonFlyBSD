#include <machine/asm.h>
#include <sys/syscall.h>

/* pipe and pipe2 return the file descriptors in a0 and a1. */
ENTRY(__sys_pipe)
	li	t0, SYS_pipe
	j	.Lpipe
END(__sys_pipe)
WEAK_REFERENCE(__sys_pipe, pipe)
WEAK_REFERENCE(__sys_pipe, _pipe)

ENTRY(__sys_pipe2)
	li	t0, SYS_pipe2
.Lpipe:
	addi	sp, sp, -16
	.cfi_adjust_cfa_offset 16
	sd	a0, 0(sp)
	ecall
	ld	t1, 0(sp)
	addi	sp, sp, 16
	.cfi_adjust_cfa_offset -16
	beqz	t0, 1f
	tail	__cerror
1:	sw	a0, 0(t1)
	sw	a1, 4(t1)
	li	a0, 0
	ret
END(__sys_pipe2)
WEAK_REFERENCE(__sys_pipe2, pipe2)
WEAK_REFERENCE(__sys_pipe2, _pipe2)

	.section .note.GNU-stack,"",@progbits
