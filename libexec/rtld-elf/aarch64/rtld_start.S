	.text
	.globl resident_start, .rtld_start
	.type .rtld_start, %function
resident_start:
.rtld_start:
	mov	x29, xzr
	mov	x19, x0		/* Preserve the argument pointer across _rtld. */
	sub	sp, sp, #16
	mov	x1, sp
	add	x2, sp, #8
	bl	_rtld
	mov	x16, x0
	ldp	x1, x2, [sp], #16
	mov	x0, x19
	br	x16
	.size .rtld_start, .-.rtld_start

	.globl _rtld_tlsdesc_static
	.hidden _rtld_tlsdesc_static
	.type _rtld_tlsdesc_static, %function
_rtld_tlsdesc_static:
	ldr	x0, [x0, #8]
	ret
	.size _rtld_tlsdesc_static, .-_rtld_tlsdesc_static

/* PLT0 saved the slot address and LR. x16 now points at GOT[2]. */
	.globl _rtld_bind_start
	.type _rtld_bind_start, %function
_rtld_bind_start:
	sub	sp, sp, #208
	stp	x0, x1, [sp]
	stp	x2, x3, [sp, #16]
	stp	x4, x5, [sp, #32]
	stp	x6, x7, [sp, #48]
	str	x8, [sp, #64]
	stp	q0, q1, [sp, #80]
	stp	q2, q3, [sp, #112]
	stp	q4, q5, [sp, #144]
	stp	q6, q7, [sp, #176]
	ldr	x0, [x16, #-8]
	ldr	x1, [sp, #208]
	sub	x1, x1, x16
	sub	x1, x1, #8
	add	x1, x1, x1, lsl #1
	add	x2, sp, #224
	bl	_rtld_bind
	mov	x17, x0
	ldp	q0, q1, [sp, #80]
	ldp	q2, q3, [sp, #112]
	ldp	q4, q5, [sp, #144]
	ldp	q6, q7, [sp, #176]
	ldr	x8, [sp, #64]
	ldp	x6, x7, [sp, #48]
	ldp	x4, x5, [sp, #32]
	ldp	x2, x3, [sp, #16]
	ldp	x0, x1, [sp], #208
	ldp	x16, x30, [sp], #16
	br	x17
	.size _rtld_bind_start, .-_rtld_bind_start
	.section .note.GNU-stack,"",%progbits
