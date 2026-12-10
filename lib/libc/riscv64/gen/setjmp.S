#include <machine/asm.h>

/* Save the LP64D callee-saved registers and, when requested, the mask. */
#define FCSR		208
#define SAVE_MASK	212
#define MASK		216

ENTRY(_setjmp)
	li	a1, 0
	j	sigsetjmp
END(_setjmp)

ENTRY(setjmp)
	li	a1, 1
	j	sigsetjmp
END(setjmp)

ENTRY(sigsetjmp)
	sd	ra, 0(a0)
	sd	sp, 8(a0)
	sd	s0, 16(a0)
	sd	s1, 24(a0)
	sd	s2, 32(a0)
	sd	s3, 40(a0)
	sd	s4, 48(a0)
	sd	s5, 56(a0)
	sd	s6, 64(a0)
	sd	s7, 72(a0)
	sd	s8, 80(a0)
	sd	s9, 88(a0)
	sd	s10, 96(a0)
	sd	s11, 104(a0)
	fsd	fs0, 112(a0)
	fsd	fs1, 120(a0)
	fsd	fs2, 128(a0)
	fsd	fs3, 136(a0)
	fsd	fs4, 144(a0)
	fsd	fs5, 152(a0)
	fsd	fs6, 160(a0)
	fsd	fs7, 168(a0)
	fsd	fs8, 176(a0)
	fsd	fs9, 184(a0)
	fsd	fs10, 192(a0)
	fsd	fs11, 200(a0)
	frcsr	t0
	sw	t0, FCSR(a0)
	sw	a1, SAVE_MASK(a0)
	beqz	a1, 1f
	addi	sp, sp, -16
	sd	ra, 0(sp)
	addi	a2, a0, MASK
	li	a1, 0
	li	a0, 1
	call	_sigprocmask
	ld	ra, 0(sp)
	addi	sp, sp, 16
1:	li	a0, 0
	ret
END(sigsetjmp)

ENTRY(__siglongjmp)
	lw	t0, SAVE_MASK(a0)
	beqz	t0, ___longjmp
	j	__longjmp
END(__siglongjmp)
WEAK_REFERENCE(__siglongjmp, siglongjmp)

ENTRY(__longjmp)
	addi	sp, sp, -16
	sd	a0, 0(sp)
	sd	a1, 8(sp)
	addi	a1, a0, MASK
	li	a2, 0
	li	a0, 3
	call	_sigprocmask
	ld	a0, 0(sp)
	ld	a1, 8(sp)
	addi	sp, sp, 16
	j	___longjmp
END(__longjmp)
WEAK_REFERENCE(__longjmp, longjmp)

ENTRY(___longjmp)
	ld	ra, 0(a0)
	ld	sp, 8(a0)
	ld	s0, 16(a0)
	ld	s1, 24(a0)
	ld	s2, 32(a0)
	ld	s3, 40(a0)
	ld	s4, 48(a0)
	ld	s5, 56(a0)
	ld	s6, 64(a0)
	ld	s7, 72(a0)
	ld	s8, 80(a0)
	ld	s9, 88(a0)
	ld	s10, 96(a0)
	ld	s11, 104(a0)
	fld	fs0, 112(a0)
	fld	fs1, 120(a0)
	fld	fs2, 128(a0)
	fld	fs3, 136(a0)
	fld	fs4, 144(a0)
	fld	fs5, 152(a0)
	fld	fs6, 160(a0)
	fld	fs7, 168(a0)
	fld	fs8, 176(a0)
	fld	fs9, 184(a0)
	fld	fs10, 192(a0)
	fld	fs11, 200(a0)
	lw	t0, FCSR(a0)
	fscsr	t0
	seqz	a0, a1
	add	a0, a0, a1
	ret
END(___longjmp)
WEAK_REFERENCE(___longjmp, _longjmp)
	.section .note.GNU-stack,"",@progbits
