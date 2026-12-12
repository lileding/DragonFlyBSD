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

/*
 * ACPI PCIe ECAM (PNP0A08 / PNP0A03) host bridge attachment built on the
 * portable ECAM core in pci_host_ecam.c.
 */

#include "opt_acpi.h"
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/module.h>

#include "acpi.h"
#include <dev/acpica/acpivar.h>
#include <dev/acpica/acpi_pcibvar.h>

#include <bus/pci/pcireg.h>
#include <bus/pci/pcivar.h>
#include <bus/pci/pcib_private.h>
#include <bus/pci/pci_host_ecam.h>

#include "pcib_if.h"

struct pci_ecam_acpi_softc {
	/* Must stay first so generic pci_ecam_* methods cast directly. */
	struct pci_ecam_softc	ecam;
	ACPI_HANDLE		ap_handle;
	ACPI_BUFFER		ap_prt;
};

static ACPI_STATUS
acpi_ecam_add_window(struct pci_ecam_config *cfg, uint8_t rtype,
    uint8_t caching, uint64_t min, uint64_t t_off, uint64_t len)
{
	struct pci_ecam_range *rng;

	if (len == 0)
		return (AE_OK);

	if (rtype == ACPI_BUS_NUMBER_RANGE) {
		cfg->bus_start = (int)min;
		cfg->bus_end = (int)(min + len - 1);
		return (AE_OK);
	}

	if (rtype != ACPI_IO_RANGE && rtype != ACPI_MEMORY_RANGE)
		return (AE_OK);

	if (cfg->nranges >= PCI_ECAM_MAX_RANGES)
		return (AE_OK);

	rng = &cfg->ranges[cfg->nranges++];
	rng->pci_base = min;
	rng->cpu_base = min + t_off;
	rng->size = len;
	if (rtype == ACPI_IO_RANGE) {
		rng->flags = PCI_ECAM_RANGE_IO;
	} else {
		rng->flags = (min + len - 1 > 0xffffffffULL) ?
		    PCI_ECAM_RANGE_MMIO64 : PCI_ECAM_RANGE_MMIO32;
		if (caching == ACPI_PREFETCHABLE_MEMORY)
			rng->flags |= PCI_ECAM_RANGE_PREFETCH;
	}
	return (AE_OK);
}

static ACPI_STATUS
acpi_ecam_crs_cb(ACPI_RESOURCE *res, void *ctx)
{
	struct pci_ecam_acpi_softc *sc = ctx;
	struct pci_ecam_config *cfg = &sc->ecam.cfg;

	switch (res->Type) {
	case ACPI_RESOURCE_TYPE_ADDRESS16:
		return (acpi_ecam_add_window(cfg,
		    res->Data.Address16.ResourceType,
		    res->Data.Address16.Info.Mem.Caching,
		    res->Data.Address16.Address.Minimum,
		    res->Data.Address16.Address.TranslationOffset,
		    res->Data.Address16.Address.AddressLength));
	case ACPI_RESOURCE_TYPE_ADDRESS32:
		return (acpi_ecam_add_window(cfg,
		    res->Data.Address32.ResourceType,
		    res->Data.Address32.Info.Mem.Caching,
		    res->Data.Address32.Address.Minimum,
		    res->Data.Address32.Address.TranslationOffset,
		    res->Data.Address32.Address.AddressLength));
	case ACPI_RESOURCE_TYPE_ADDRESS64:
		return (acpi_ecam_add_window(cfg,
		    res->Data.Address64.ResourceType,
		    res->Data.Address64.Info.Mem.Caching,
		    res->Data.Address64.Address.Minimum,
		    res->Data.Address64.Address.TranslationOffset,
		    res->Data.Address64.Address.AddressLength));
	case ACPI_RESOURCE_TYPE_EXTENDED_ADDRESS64:
		return (acpi_ecam_add_window(cfg,
		    res->Data.ExtAddress64.ResourceType,
		    res->Data.ExtAddress64.Info.Mem.Caching,
		    res->Data.ExtAddress64.Address.Minimum,
		    res->Data.ExtAddress64.Address.TranslationOffset,
		    res->Data.ExtAddress64.Address.AddressLength));
	default:
		return (AE_OK);
	}
}

static int
acpi_pcib_ecam_probe(device_t dev)
{
	static char *pcib_ids[] = { "PNP0A08", "PNP0A03", NULL };

	if (acpi_disabled("pcib") ||
	    ACPI_ID_PROBE(device_get_parent(dev), dev, pcib_ids) == NULL ||
	    !acpi_DeviceIsPresent(dev))
		return (ENXIO);

	device_set_desc(dev, "ACPI PCIe ECAM host bridge");
	return (BUS_PROBE_DEFAULT);
}

static int
acpi_pcib_ecam_attach(device_t dev)
{
	struct pci_ecam_acpi_softc *sc = device_get_softc(dev);
	struct pci_ecam_config *cfg = &sc->ecam.cfg;
	ACPI_STATUS status;
	uint64_t mcfg_base;
	uint8_t mcfg_start, mcfg_end;
	uint32_t osc_buf[3];
	int seg, bus, error;

	sc->ap_handle = acpi_get_handle(dev);

	if (ACPI_FAILURE(acpi_GetInteger(sc->ap_handle, "_SEG", &seg)))
		seg = 0;
	if (ACPI_FAILURE(acpi_GetInteger(sc->ap_handle, "_BBN", &bus)))
		bus = 0;

	bzero(cfg, sizeof(*cfg));
	cfg->domain = seg;
	cfg->bus_start = bus;
	cfg->bus_end = 255;

	status = AcpiWalkResources(sc->ap_handle, "_CRS",
	    acpi_ecam_crs_cb, sc);
	if (ACPI_FAILURE(status)) {
		device_printf(dev, "could not walk _CRS - %s\n",
		    AcpiFormatException(status));
		return (ENXIO);
	}

	if (pci_ecam_find_mcfg((uint16_t)cfg->domain, cfg->bus_start,
	    &mcfg_base, &mcfg_start, &mcfg_end) != 0) {
		device_printf(dev, "no MCFG entry for seg %d bus %d\n",
		    cfg->domain, cfg->bus_start);
		return (ENXIO);
	}

	if (cfg->bus_end > mcfg_end)
		cfg->bus_end = mcfg_end;
	if (cfg->bus_end < cfg->bus_start)
		cfg->bus_end = mcfg_end;

	cfg->ecam_base = mcfg_base +
	    ((uint64_t)(cfg->bus_start - mcfg_start) << 20);
	cfg->ecam_size = (uint64_t)(cfg->bus_end - cfg->bus_start + 1) << 20;

	/* Request native PCIe capabilities if _OSC is implemented. */
	osc_buf[0] = 0;
	osc_buf[1] = 0x1f;
	osc_buf[2] = 0x1d;
	(void)acpi_eval_osc(dev, sc->ap_handle,
	    "33DB4D5B-1FF7-401C-9657-7441C03DD766", 1, osc_buf, 3);

	error = pci_ecam_common_attach(dev, &sc->ecam);
	if (error != 0)
		return (error);
	return (acpi_pcib_attach(dev, &sc->ap_prt, -1));
}

static int
acpi_pcib_ecam_read_ivar(device_t dev, device_t child, int which,
    uintptr_t *result)
{
	struct pci_ecam_acpi_softc *sc = device_get_softc(dev);

	if (which == ACPI_IVAR_HANDLE) {
		*result = (uintptr_t)sc->ap_handle;
		return (0);
	}
	return (pci_ecam_read_ivar(dev, child, which, result));
}

static int
acpi_pcib_ecam_route_interrupt(device_t pcib, device_t dev, int pin)
{
	struct pci_ecam_acpi_softc *sc = device_get_softc(pcib);

	return (acpi_pcib_route_interrupt(pcib, dev, pin, &sc->ap_prt));
}

static device_method_t acpi_pcib_ecam_methods[] = {
	/* Device interface */
	DEVMETHOD(device_probe,		acpi_pcib_ecam_probe),
	DEVMETHOD(device_attach,	acpi_pcib_ecam_attach),
	DEVMETHOD(device_shutdown,	bus_generic_shutdown),
	DEVMETHOD(device_suspend,	bus_generic_suspend),
	DEVMETHOD(device_resume,	bus_generic_resume),

	/* Bus interface */
	DEVMETHOD(bus_print_child,	bus_generic_print_child),
	DEVMETHOD(bus_read_ivar,	acpi_pcib_ecam_read_ivar),
	DEVMETHOD(bus_alloc_resource,	pci_ecam_alloc_resource),
	DEVMETHOD(bus_activate_resource, pci_ecam_activate_resource),
	DEVMETHOD(bus_deactivate_resource, pci_ecam_deactivate_resource),
	DEVMETHOD(bus_release_resource,	pci_ecam_release_resource),
	DEVMETHOD(bus_setup_intr,	bus_generic_setup_intr),
	DEVMETHOD(bus_teardown_intr,	bus_generic_teardown_intr),

	/* pcib interface */
	DEVMETHOD(pcib_maxslots,	pci_ecam_maxslots),
	DEVMETHOD(pcib_read_config,	pci_ecam_read_config),
	DEVMETHOD(pcib_write_config,	pci_ecam_write_config),
	DEVMETHOD(pcib_route_interrupt,	acpi_pcib_ecam_route_interrupt),
	DEVMETHOD(pcib_alloc_msi,	pci_ecam_alloc_msi),
	DEVMETHOD(pcib_release_msi,	pci_ecam_release_msi),
	DEVMETHOD(pcib_alloc_msix,	pci_ecam_alloc_msix),
	DEVMETHOD(pcib_release_msix,	pci_ecam_release_msix),
	DEVMETHOD(pcib_map_msi,		pci_ecam_map_msi),

	DEVMETHOD_END
};

static devclass_t pcib_devclass;

DEFINE_CLASS_0(pcib, acpi_pcib_ecam_driver, acpi_pcib_ecam_methods,
    sizeof(struct pci_ecam_acpi_softc));
DRIVER_MODULE(acpi_pcib_ecam, acpi, acpi_pcib_ecam_driver, pcib_devclass,
    NULL, NULL);
MODULE_DEPEND(acpi_pcib_ecam, acpi, 1, 1, 1);
