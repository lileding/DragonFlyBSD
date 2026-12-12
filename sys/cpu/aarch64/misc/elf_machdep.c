/*-
 * Copyright 1996-1998 John D. Polstra.
 * All rights reserved.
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
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 * $FreeBSD: src/sys/i386/i386/elf_machdep.c,v 1.8 1999/12/21 11:14:02 eivind Exp $
 */

/*
 * ELF brand for DragonFly/arm64 binaries, after the x86_64 one.
 */

#include <sys/param.h>
#include <sys/kernel.h>
#include <sys/systm.h>
#include <sys/linker.h>
#include <sys/sysent.h>
#include <sys/imgact_elf.h>
#include <sys/syscall.h>
#include <sys/signalvar.h>
#include <sys/vnode.h>
#include <machine/elf.h>
#include <machine/md_var.h>

static struct sysentvec elf64_dragonfly_sysvec = {
	.sv_size	= SYS_MAXSYSCALL,
	.sv_table	= sysent,
	.sv_sigsize	= 0,
	.sv_sigtbl	= NULL,
	.sv_errsize	= 0,
	.sv_errtbl	= NULL,
	.sv_transtrap	= NULL,
	.sv_fixup	= __elfN(dragonfly_fixup),
	.sv_sendsig	= sendsig,
	.sv_sigcode	= sigcode,
	.sv_szsigcode	= &szsigcode,
	.sv_name	= "DragonFly ELF64",
	.sv_coredump	= __elfN(coredump),
	.sv_imgact_try	= NULL,
	.sv_minsigstksz	= MINSIGSTKSZ,
};

static Elf64_Brandinfo dragonfly_brand_info = {
	.brand		= ELFOSABI_NONE,
	.machine	= EM_AARCH64,
	.compat_3_brand	= "DragonFly",
	.emul_path	= NULL,
	.interp_path	= "/libexec/ld-elf.so.2",
	.sysvec		= &elf64_dragonfly_sysvec,
	.interp_newpath	= NULL,
	.flags		= BI_CAN_EXEC_DYN | BI_BRAND_NOTE,
	.brand_note	= &elf64_dragonfly_brandnote,
};

SYSINIT(elf64, SI_SUB_EXEC, SI_ORDER_FIRST,
	(sysinit_cfunc_t) elf64_insert_brand_entry,
	&dragonfly_brand_info);

/* Resolve module-local pointers before reading dependency metadata. */
int
elf_reloc_local(linker_file_t lf, Elf_Addr relocbase, const void *data,
    int type, elf_lookup_fn lookup)
{
	const Elf_Rela *rela = data;

	if (type != ELF_RELOC_RELA)
		return (-1);
	if (ELF_R_TYPE(rela->r_info) == R_AARCH64_RELATIVE)
		return (elf_reloc(lf, relocbase, data, type, lookup));
	return (0);
}

int
elf_reloc(linker_file_t lf, Elf_Addr relocbase, const void *data, int type,
    elf_lookup_fn lookup)
{
	const Elf_Rela *rela = data;
	Elf_Addr *where, addr;

	if (type != ELF_RELOC_RELA)
		return (-1);
	where = (Elf_Addr *)(relocbase + rela->r_offset);
	switch (ELF_R_TYPE(rela->r_info)) {
	case R_AARCH64_NONE:
		return (0);
	case R_AARCH64_RELATIVE:
		addr = relocbase;
		break;
	case R_AARCH64_ABS64:
	case R_AARCH64_GLOB_DAT:
	case R_AARCH64_JUMP_SLOT:
		if (lookup(lf, ELF_R_SYM(rela->r_info), 1, &addr) != 0)
			return (-1);
		break;
	default:
		kprintf("kldload: unsupported arm64 relocation %lu\n",
		    (u_long)ELF_R_TYPE(rela->r_info));
		return (-1);
	}
	*where = addr + rela->r_addend;
	return (0);
}
