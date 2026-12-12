/*-
 * Copyright (c) 2026 The DragonFly Project.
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

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/systm.h>

#include "acpi.h"
#include <dev/acpica/acpivar.h>
#include <dev/acpica/acpi_sci_var.h>
#include <dev/acpica/acpi_cpu.h>
#include <dev/acpica/acpi_cpu_cstate.h>
#include <dev/acpica/acpi_cpu_pstate.h>

ACPI_STATUS
AcpiOsInitialize(void)
{
	return (AE_OK);
}

ACPI_STATUS
AcpiOsTerminate(void)
{
	return (AE_OK);
}

int
acpi_machdep_init(device_t dev __unused)
{
	return (0);
}

int
acpi_machdep_quirks(int *quirks)
{
	*quirks |= ACPI_Q_TIMER;
	return (0);
}

void
acpi_sci_config(void)
{
}

int
acpi_sci_enabled(void)
{
	return (0);
}

int
acpi_sci_pci_shareable(void)
{
	return (0);
}

uint32_t
acpi_cpu_md_features(void)
{
	return (0);
}

int
acpi_cst_md_cx_setup(struct acpi_cst_cx *cx __unused)
{
	return (EOPNOTSUPP);
}

const struct acpi_pst_md *
acpi_pst_md_probe(void)
{
	return (NULL);
}

int
acpi_sleep_machdep(struct acpi_softc *sc __unused, int state __unused)
{
	return (EOPNOTSUPP);
}
