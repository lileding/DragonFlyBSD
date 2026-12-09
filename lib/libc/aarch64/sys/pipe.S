#include <machine/asm.h>
#include <sys/syscall.h>

/* Both calls return the descriptors in x0 and x1. */
ENTRY(__sys_pipe)
	mov	x8, SYS_pipe
	b	.Lpipe
END(__sys_pipe)
WEAK_REFERENCE(__sys_pipe, pipe)
WEAK_REFERENCE(__sys_pipe, _pipe)

ENTRY(__sys_pipe2)
	mov	x8, SYS_pipe2
.Lpipe:
	str	x0, [sp, #-16]!
	.cfi_adjust_cfa_offset 16
	svc	#0
	ldr	x2, [sp], #16
	.cfi_adjust_cfa_offset -16
	b.cc	1f
	b	__cerror
1:	stp	w0, w1, [x2]
	mov	w0, wzr
	ret
END(__sys_pipe2)
WEAK_REFERENCE(__sys_pipe2, pipe2)
WEAK_REFERENCE(__sys_pipe2, _pipe2)

	.section .note.GNU-stack,"",%progbits
