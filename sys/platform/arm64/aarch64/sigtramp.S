/*-
 * Copyright (c) 2014 The FreeBSD Foundation
 * Copyright (c) 2026 The DragonFly Project.
 *
 * This software was developed by Andrew Turner under sponsorship from
 * the FreeBSD Foundation.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include <machine/asm.h>
#include <sys/syscall.h>

#include "assym.h"

/*
 * Signal trampoline, copied by exec to just below PS_STRINGS, so it
 * must be position independent.  sendsig() enters it with the handler
 * in x8, the handler's arguments in x0-x3 and sp pointing at the
 * struct sigframe.  When the handler returns, the saved context goes
 * back to sigreturn(2), and if that fails the process exits.  Calling
 * the handler from here (as FreeBSD does) lets debuggers unwind
 * through a signal frame.
 */
	.text
	.align	2
	.globl	sigcode
sigcode:
	blr	x8
	mov	x0, sp
	add	x0, x0, #SF_UC
1:
	mov	x8, #SYS_sigreturn
	svc	#0

	/* sigreturn failed, exit */
	mov	x8, #SYS_exit
	svc	#0

	b	1b
	.align	3
esigcode:

	.data
	.align	2
	.globl	szsigcode
szsigcode:
	.long	esigcode - sigcode

	.section .note.GNU-stack,"",%progbits
