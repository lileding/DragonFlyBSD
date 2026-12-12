/*-
 * Copyright (c) 2002 Mitsuru IWASAKI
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

/*
 * acpica_machdep.h - arch-specific defines for ACPICA on arm64.
 */

#ifndef _MACHINE_ACPICA_MACHDEP_H_
#define	_MACHINE_ACPICA_MACHDEP_H_

#ifdef _KERNEL

/* Select the reduced hardware model at runtime from the FADT. */
#define	ACPI_REDUCED_HARDWARE	0

#define	ACPI_DISABLE_IRQS()	cpu_disable_intr()
#define	ACPI_ENABLE_IRQS()	cpu_enable_intr()

/* Section 5.2.9.1: global lock acquire/release functions */
int	acpi_acquire_global_lock(uint32_t *);
int	acpi_release_global_lock(uint32_t *);
#define	ACPI_ACQUIRE_GLOBAL_LOCK(FACSptr, Acq) \
	((Acq) = acpi_acquire_global_lock(&(FACSptr)->GlobalLock))
#define	ACPI_RELEASE_GLOBAL_LOCK(FACSptr, Acq) \
	((Acq) = acpi_release_global_lock(&(FACSptr)->GlobalLock))

#endif /* _KERNEL */

#endif /* _MACHINE_ACPICA_MACHDEP_H_ */
