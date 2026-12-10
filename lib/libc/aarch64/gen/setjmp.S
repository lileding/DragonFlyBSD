#include <machine/asm.h>

/* AAPCS64 nonvolatile registers, SP, FPCR, signal flag and sigset_t. */
#define SAVE_MASK	176
#define MASK		184

ENTRY(_setjmp)
	mov	w1, wzr
	b	sigsetjmp
END(_setjmp)

ENTRY(setjmp)
	mov	w1, #1
	b	sigsetjmp
END(setjmp)

ENTRY(sigsetjmp)
	stp	x19, x20, [x0, #0]
	stp	x21, x22, [x0, #16]
	stp	x23, x24, [x0, #32]
	stp	x25, x26, [x0, #48]
	stp	x27, x28, [x0, #64]
	stp	x29, x30, [x0, #80]
	mov	x2, sp
	mrs	x3, fpcr
	stp	x2, x3, [x0, #96]
	stp	d8, d9, [x0, #112]
	stp	d10, d11, [x0, #128]
	stp	d12, d13, [x0, #144]
	stp	d14, d15, [x0, #160]
	str	w1, [x0, #SAVE_MASK]
	cbz	w1, 1f
	stp	x29, x30, [sp, #-16]!
	mov	x29, sp
	add	x2, x0, #MASK
	mov	x1, xzr
	mov	w0, #1			/* SIG_BLOCK */
	bl	_sigprocmask
	ldp	x29, x30, [sp], #16
1:	mov	w0, wzr
	ret
END(sigsetjmp)

ENTRY(__siglongjmp)
	ldr	w2, [x0, #SAVE_MASK]
	cbz	w2, ___longjmp
	b	__longjmp
END(__siglongjmp)
WEAK_REFERENCE(__siglongjmp, siglongjmp)

ENTRY(__longjmp)
	stp	x0, x1, [sp, #-16]!
	add	x1, x0, #MASK
	mov	x2, xzr
	mov	w0, #3			/* SIG_SETMASK */
	bl	_sigprocmask
	ldp	x0, x1, [sp], #16
	b	___longjmp
END(__longjmp)
WEAK_REFERENCE(__longjmp, longjmp)

ENTRY(___longjmp)
	ldp	x19, x20, [x0, #0]
	ldp	x21, x22, [x0, #16]
	ldp	x23, x24, [x0, #32]
	ldp	x25, x26, [x0, #48]
	ldp	x27, x28, [x0, #64]
	ldp	x29, x30, [x0, #80]
	ldp	x2, x3, [x0, #96]
	ldp	d8, d9, [x0, #112]
	ldp	d10, d11, [x0, #128]
	ldp	d12, d13, [x0, #144]
	ldp	d14, d15, [x0, #160]
	msr	fpcr, x3
	mov	sp, x2
	cmp	w1, #0
	csinc	w0, w1, wzr, ne
	ret
END(___longjmp)
WEAK_REFERENCE(___longjmp, _longjmp)

	.section .note.GNU-stack,"",%progbits
