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
 * Generic PCI Express ECAM (pci-host-ecam-generic) host bridge driver.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/machintr.h>
#include <sys/module.h>
#include <sys/rman.h>

#include <vm/vm.h>
#include <vm/pmap.h>

#include <bus/pci/pcireg.h>
#include <bus/pci/pcivar.h>
#include <bus/pci/pcib_private.h>
#include <bus/pci/pci_cfgreg.h>
#include <bus/pci/pci_host_ecam.h>

#include "pcib_if.h"

struct pci_ecam_mcfg_entry {
	int		valid;
	uint16_t	domain;
	uint8_t		bus_start;
	uint8_t		bus_end;
	uint64_t	base;
	uint64_t	size;
	vm_offset_t	va;
};

static struct pci_ecam_config pci_ecam_configs[PCI_ECAM_MAX_UNITS];
static int pci_ecam_config_valid[PCI_ECAM_MAX_UNITS];
static struct pci_ecam_mcfg_entry pci_ecam_mcfg[PCI_ECAM_MAX_UNITS];

void
pci_ecam_register_mcfg(uint16_t domain, uint64_t base,
    uint8_t start_bus, uint8_t end_bus)
{
	int i, free_idx = -1;

	if (base == 0 || end_bus < start_bus)
		return;
	for (i = 0; i < PCI_ECAM_MAX_UNITS; i++) {
		struct pci_ecam_mcfg_entry *m = &pci_ecam_mcfg[i];

		if (m->valid && m->domain == domain &&
		    m->bus_start == start_bus) {
			m->base = base;
			m->bus_end = end_bus;
			m->size = (uint64_t)(end_bus - start_bus + 1) << 20;
			return;
		}
		if (!m->valid && free_idx < 0)
			free_idx = i;
	}
	if (free_idx >= 0) {
		struct pci_ecam_mcfg_entry *m = &pci_ecam_mcfg[free_idx];

		m->valid = 1;
		m->domain = domain;
		m->bus_start = start_bus;
		m->bus_end = end_bus;
		m->base = base;
		m->size = (uint64_t)(end_bus - start_bus + 1) << 20;
		m->va = 0;
	}
}

int
pci_ecam_find_mcfg(uint16_t domain, int bus, uint64_t *basep,
    uint8_t *startp, uint8_t *endp)
{
	int i;

	for (i = 0; i < PCI_ECAM_MAX_UNITS; i++) {
		const struct pci_ecam_mcfg_entry *m = &pci_ecam_mcfg[i];

		if (!m->valid || m->domain != domain)
			continue;
		if (bus < m->bus_start || bus > m->bus_end)
			continue;
		if (basep != NULL)
			*basep = m->base;
		if (startp != NULL)
			*startp = m->bus_start;
		if (endp != NULL)
			*endp = m->bus_end;
		return (0);
	}
	return (ENOENT);
}

static vm_offset_t
pci_ecam_raw_vaddr(int domain, int bus, int slot, int func, int reg, int bytes)
{
	int i;

	if (bus < 0 || slot < 0 || slot > PCI_SLOTMAX ||
	    func < 0 || func > PCI_FUNCMAX ||
	    reg < 0 || reg > PCIE_REGMAX ||
	    (bytes != 1 && bytes != 2 && bytes != 4) ||
	    (reg & (bytes - 1)) != 0)
		return (0);

	for (i = 0; i < PCI_ECAM_MAX_UNITS; i++) {
		struct pci_ecam_mcfg_entry *m = &pci_ecam_mcfg[i];
		uint64_t off;

		if (!m->valid || m->domain != (uint16_t)domain)
			continue;
		if (bus < m->bus_start || bus > m->bus_end)
			continue;
		off = ((uint64_t)(bus - m->bus_start) << 20) |
		    ((uint64_t)slot << 15) |
		    ((uint64_t)func << 12) |
		    (uint64_t)reg;
		if (off + (uint64_t)bytes > m->size)
			return (0);
		if (m->va == 0) {
			m->va = (vm_offset_t)pmap_mapdev(m->base, m->size);
			if (m->va == 0)
				return (0);
		}
		return (m->va + (vm_offset_t)off);
	}
	return (0);
}

u_int32_t
pci_ecam_cfgread_dom(int domain, int bus, int slot, int func, int reg,
    int bytes)
{
	vm_offset_t va;

	va = pci_ecam_raw_vaddr(domain, bus, slot, func, reg, bytes);
	if (va == 0)
		return (~0U);
	switch (bytes) {
	case 1:
		return (*(volatile uint8_t *)va);
	case 2:
		return (*(volatile uint16_t *)va);
	case 4:
		return (*(volatile uint32_t *)va);
	default:
		return (~0U);
	}
}

void
pci_ecam_cfgwrite_dom(int domain, int bus, int slot, int func, int reg,
    u_int32_t data, int bytes)
{
	vm_offset_t va;

	va = pci_ecam_raw_vaddr(domain, bus, slot, func, reg, bytes);
	if (va == 0)
		return;
	switch (bytes) {
	case 1:
		*(volatile uint8_t *)va = (uint8_t)data;
		break;
	case 2:
		*(volatile uint16_t *)va = (uint16_t)data;
		break;
	case 4:
		*(volatile uint32_t *)va = data;
		break;
	}
}

#if defined(__riscv) || defined(__aarch64__)
int
pcie_cfgregopen(uint64_t base, uint8_t minbus, uint8_t maxbus)
{
	pci_ecam_register_mcfg(0, base, minbus, maxbus);
	return (1);
}

int
pci_cfgregopen(void)
{
	int i;

	for (i = 0; i < PCI_ECAM_MAX_UNITS; i++) {
		if (pci_ecam_mcfg[i].valid)
			return (1);
	}
	return (0);
}

u_int32_t
pci_cfgregread(int bus, int slot, int func, int reg, int bytes)
{
	return (pci_ecam_cfgread_dom(0, bus, slot, func, reg, bytes));
}

void
pci_cfgregwrite(int bus, int slot, int func, int reg, u_int32_t data,
    int bytes)
{
	pci_ecam_cfgwrite_dom(0, bus, slot, func, reg, data, bytes);
}
#endif

void
pci_ecam_register_config(int unit, const struct pci_ecam_config *cfg)
{
	if (unit < 0 || unit >= PCI_ECAM_MAX_UNITS || cfg == NULL)
		return;
	pci_ecam_configs[unit] = *cfg;
	pci_ecam_config_valid[unit] = 1;
	pci_ecam_register_mcfg((uint16_t)cfg->domain, cfg->ecam_base,
	    (uint8_t)cfg->bus_start, (uint8_t)cfg->bus_end);
}

static int
pci_ecam_init_rman(struct rman *rm, const char *descr, uint32_t type_mask,
    const struct pci_ecam_config *cfg)
{
	int i, added = 0;

	rm->rm_start = 0;
	rm->rm_end = ~0ul;
	rm->rm_type = RMAN_ARRAY;
	rm->rm_descr = descr;
	if (rman_init(rm, -1) != 0)
		return (0);

	for (i = 0; i < cfg->nranges; i++) {
		const struct pci_ecam_range *rng = &cfg->ranges[i];
		u_long rstart, rend;

		if ((rng->flags & type_mask) == 0 || rng->size == 0)
			continue;
		rstart = (u_long)rng->pci_base;
		rend = (u_long)(rng->pci_base + rng->size - 1);
		if (rend < rstart)
			continue;
		if (rman_manage_region(rm, rstart, rend) == 0)
			added = 1;
	}

	if (!added)
		rman_fini(rm);
	return (added);
}

static const struct pci_ecam_range *
pci_ecam_find_range(const struct pci_ecam_config *cfg, int type,
    u_long start, u_long end)
{
	uint32_t mask;
	int i;

	mask = (type == SYS_RES_IOPORT) ?
	    PCI_ECAM_RANGE_IO : (PCI_ECAM_RANGE_MMIO32 | PCI_ECAM_RANGE_MMIO64);

	for (i = 0; i < cfg->nranges; i++) {
		const struct pci_ecam_range *rng = &cfg->ranges[i];
		uint64_t rstart, rend;

		if ((rng->flags & mask) == 0 || rng->size == 0)
			continue;
		rstart = rng->pci_base;
		rend = rng->pci_base + rng->size - 1;
		if ((uint64_t)start >= rstart && (uint64_t)end <= rend)
			return (rng);
	}
	return (NULL);
}

static int
pci_ecam_probe(device_t dev)
{
	int unit = device_get_unit(dev);

	if (unit < 0 || unit >= PCI_ECAM_MAX_UNITS || !pci_ecam_config_valid[unit])
		return (ENXIO);

	device_set_desc(dev, "Generic PCIe ECAM host bridge");
	return (BUS_PROBE_GENERIC);
}

int
pci_ecam_common_attach(device_t dev, struct pci_ecam_softc *sc)
{
	sc->dev = dev;
	/* Share the configuration mapping with early AML PCI accesses. */
	sc->ecam_va = pci_ecam_raw_vaddr(sc->cfg.domain, sc->cfg.bus_start,
	    0, 0, 0, 4);
	if (sc->ecam_va == 0)
		return (ENXIO);

	sc->has_pio = pci_ecam_init_rman(&sc->pio_rman,
	    "PCIe ECAM I/O ports", PCI_ECAM_RANGE_IO, &sc->cfg);
	sc->has_mmio32 = pci_ecam_init_rman(&sc->mmio32_rman,
	    "PCIe ECAM 32-bit MMIO", PCI_ECAM_RANGE_MMIO32, &sc->cfg);
	sc->has_mmio64 = pci_ecam_init_rman(&sc->mmio64_rman,
	    "PCIe ECAM 64-bit MMIO", PCI_ECAM_RANGE_MMIO64, &sc->cfg);

	device_printf(dev, "ECAM PA 0x%lx size 0x%lx bus %d..%d domain %d\n",
	    (u_long)sc->cfg.ecam_base, (u_long)sc->cfg.ecam_size,
	    sc->cfg.bus_start, sc->cfg.bus_end, sc->cfg.domain);
	return (0);
}

static int
pci_ecam_attach(device_t dev)
{
	struct pci_ecam_softc *sc = device_get_softc(dev);
	int unit = device_get_unit(dev);
	int error;

	if (unit < 0 || unit >= PCI_ECAM_MAX_UNITS || !pci_ecam_config_valid[unit])
		return (ENXIO);

	sc->cfg = pci_ecam_configs[unit];
	error = pci_ecam_common_attach(dev, sc);
	if (error != 0)
		return (error);
	if (device_add_child(dev, "pci", -1) == NULL)
		return (ENXIO);
	return (bus_generic_attach(dev));
}

int
pci_ecam_read_ivar(device_t dev, device_t child __unused, int which,
    uintptr_t *result)
{
	struct pci_ecam_softc *sc = device_get_softc(dev);

	switch (which) {
	case PCIB_IVAR_DOMAIN:
		*result = (uintptr_t)sc->cfg.domain;
		return (0);
	case PCIB_IVAR_BUS:
		*result = (uintptr_t)sc->cfg.bus_start;
		return (0);
	default:
		return (ENOENT);
	}
}

int
pci_ecam_maxslots(device_t dev __unused)
{
	return (PCI_SLOTMAX);
}

static vm_offset_t
pci_ecam_cfg_vaddr(struct pci_ecam_softc *sc, u_int bus, u_int slot,
    u_int func, u_int reg, int width)
{
	uint64_t off;

	if ((int)bus < sc->cfg.bus_start || (int)bus > sc->cfg.bus_end ||
	    slot > PCI_SLOTMAX || func > PCI_FUNCMAX ||
	    reg > PCIE_REGMAX || (width != 1 && width != 2 && width != 4) ||
	    (reg & (width - 1)) != 0)
		return (0);

	off = ((uint64_t)(bus - sc->cfg.bus_start) << 20) |
	    ((uint64_t)slot << 15) |
	    ((uint64_t)func << 12) |
	    (uint64_t)reg;
	if (off + (uint64_t)width > sc->cfg.ecam_size)
		return (0);

	return (sc->ecam_va + (vm_offset_t)off);
}

u_int32_t
pci_ecam_read_config(device_t dev, u_int bus, u_int slot, u_int func,
    u_int reg, int width)
{
	struct pci_ecam_softc *sc = device_get_softc(dev);
	vm_offset_t va;
	u_int32_t val;

	va = pci_ecam_cfg_vaddr(sc, bus, slot, func, reg, width);
	if (va == 0)
		return (~0U);

	switch (width) {
	case 1:
		val = *(volatile uint8_t *)va;
		break;
	case 2:
		val = *(volatile uint16_t *)va;
		break;
	case 4:
		val = *(volatile uint32_t *)va;
		break;
	default:
		val = ~0U;
		break;
	}
	return (val);
}

void
pci_ecam_write_config(device_t dev, u_int bus, u_int slot, u_int func,
    u_int reg, u_int32_t value, int width)
{
	struct pci_ecam_softc *sc = device_get_softc(dev);
	vm_offset_t va;

	va = pci_ecam_cfg_vaddr(sc, bus, slot, func, reg, width);
	if (va == 0)
		return;

	switch (width) {
	case 1:
		*(volatile uint8_t *)va = (uint8_t)value;
		break;
	case 2:
		*(volatile uint16_t *)va = (uint16_t)value;
		break;
	case 4:
		*(volatile uint32_t *)va = value;
		break;
	}
}

static int
pci_ecam_route_interrupt(device_t pcib, device_t dev, int pin)
{
	struct pci_ecam_softc *sc = device_get_softc(pcib);
	uint32_t bus, slot, func, addr0, masked_addr0, masked_pin;
	int i;

	if (pin < 1 || pin > 4)
		return (PCI_INVALID_IRQ);

	bus = pci_get_bus(dev);
	slot = pci_get_slot(dev);
	func = pci_get_function(dev);
	addr0 = (bus << 16) | (slot << 11) | (func << 8);
	masked_addr0 = addr0 & sc->cfg.irq_map_mask[0];
	masked_pin = (uint32_t)pin & sc->cfg.irq_map_mask[3];

	for (i = 0; i < sc->cfg.nirq_map; i++) {
		const struct pci_ecam_irq_map *m = &sc->cfg.irq_map[i];

		if ((m->child_addr[0] & sc->cfg.irq_map_mask[0]) ==
		    masked_addr0 &&
		    (m->child_irq & sc->cfg.irq_map_mask[3]) == masked_pin)
			return ((int)m->parent_irq);
	}
	return (PCI_INVALID_IRQ);
}

int
pci_ecam_alloc_msi(device_t pcib __unused, device_t dev __unused,
    int count, int maxcount __unused, int *irqs, int cpuid)
{
	int error;

	if (MachIntrABI.msi_alloc == NULL)
		return (ENXIO);
	error = MachIntrABI.msi_alloc(irqs, count, cpuid);
	return ((error == EOPNOTSUPP) ? ENXIO : error);
}

int
pci_ecam_release_msi(device_t pcib __unused, device_t dev __unused,
    int count, int *irqs, int cpuid)
{
	if (MachIntrABI.msi_release != NULL)
		MachIntrABI.msi_release(irqs, count, cpuid);
	return (0);
}

int
pci_ecam_alloc_msix(device_t pcib __unused, device_t dev __unused,
    int *irq, int cpuid)
{
	int error;

	if (MachIntrABI.msix_alloc == NULL)
		return (ENXIO);
	error = MachIntrABI.msix_alloc(irq, cpuid);
	return ((error == EOPNOTSUPP) ? ENXIO : error);
}

int
pci_ecam_release_msix(device_t pcib __unused, device_t dev __unused,
    int irq, int cpuid)
{
	if (MachIntrABI.msix_release != NULL)
		MachIntrABI.msix_release(irq, cpuid);
	return (0);
}

int
pci_ecam_map_msi(device_t pcib __unused, device_t dev __unused,
    int irq, uint64_t *addr, uint32_t *data, int cpuid)
{
	if (MachIntrABI.msi_map == NULL)
		return (ENXIO);
	*addr = 0;
	*data = 0;
	MachIntrABI.msi_map(irq, addr, data, cpuid);
	return ((*addr == 0) ? ENXIO : 0);
}

struct resource *
pci_ecam_alloc_resource(device_t dev, device_t child, int type, int *rid,
    u_long start, u_long end, u_long count, u_int flags, int cpuid)
{
	struct pci_ecam_softc *sc = device_get_softc(dev);
	struct resource *rv = NULL;
	int needactivate = flags & RF_ACTIVE;
	u_int rflags = flags & ~RF_ACTIVE;

	if (type == SYS_RES_IRQ) {
		return (BUS_ALLOC_RESOURCE(device_get_parent(dev), child,
		    type, rid, start, end, count, flags, cpuid));
	}

	if (type == SYS_RES_IOPORT) {
		if (!sc->has_pio)
			return (NULL);
		rv = rman_reserve_resource(&sc->pio_rman, start, end, count,
		    rflags, child);
	} else if (type == SYS_RES_MEMORY) {
		if ((flags & RF_PREFETCHABLE) != 0 &&
		    (uint64_t)end > 0xffffffffULL && sc->has_mmio64) {
			rv = rman_reserve_resource(&sc->mmio64_rman,
			    start, end, count, rflags, child);
			if (rv == NULL && sc->has_mmio32 &&
			    (uint64_t)start <= 0xffffffffULL) {
				rv = rman_reserve_resource(&sc->mmio32_rman,
				    start, end, count, rflags, child);
			}
		} else if ((uint64_t)start >= 0x100000000ULL &&
		    sc->has_mmio64) {
			rv = rman_reserve_resource(&sc->mmio64_rman,
			    start, end, count, rflags, child);
		} else {
			if (sc->has_mmio32) {
				rv = rman_reserve_resource(&sc->mmio32_rman,
				    start, end, count, rflags, child);
			}
			if (rv == NULL && (uint64_t)end > 0xffffffffULL &&
			    sc->has_mmio64) {
				rv = rman_reserve_resource(&sc->mmio64_rman,
				    start, end, count, rflags, child);
			}
		}
	}

	if (rv == NULL)
		return (NULL);

	rman_set_rid(rv, *rid);
	if (needactivate) {
		if (bus_activate_resource(child, type, *rid, rv) != 0) {
			rman_release_resource(rv);
			return (NULL);
		}
	}
	return (rv);
}

int
pci_ecam_activate_resource(device_t dev, device_t child, int type, int rid,
    struct resource *r)
{
	struct pci_ecam_softc *sc = device_get_softc(dev);
	const struct pci_ecam_range *rng;
	vm_paddr_t cpu_pa;
	void *va;
	int error;

	if (type == SYS_RES_IRQ) {
		return (BUS_ACTIVATE_RESOURCE(device_get_parent(dev), child,
		    type, rid, r));
	}

	if (type != SYS_RES_MEMORY && type != SYS_RES_IOPORT)
		return (EINVAL);
	if (rman_get_flags(r) & RF_ACTIVE)
		return (0);

	rng = pci_ecam_find_range(&sc->cfg, type, rman_get_start(r),
	    rman_get_end(r));
	if (rng == NULL)
		return (EINVAL);

	error = rman_activate_resource(r);
	if (error)
		return (error);
	cpu_pa = (vm_paddr_t)(rng->cpu_base +
	    (rman_get_start(r) - rng->pci_base));
	va = pmap_mapdev(cpu_pa, rman_get_size(r));
	if (va == NULL) {
		rman_deactivate_resource(r);
		return (ENOMEM);
	}

	rman_set_virtual(r, va);
	rman_set_bushandle(r, (bus_space_handle_t)(uintptr_t)va);
	rman_set_bustag(r, 0);
	return (0);
}

int
pci_ecam_deactivate_resource(device_t dev, device_t child, int type, int rid,
    struct resource *r)
{
	if (type == SYS_RES_IRQ) {
		return (BUS_DEACTIVATE_RESOURCE(device_get_parent(dev), child,
		    type, rid, r));
	}
	if ((rman_get_flags(r) & RF_ACTIVE) == 0)
		return (0);
	if (type == SYS_RES_MEMORY || type == SYS_RES_IOPORT) {
		pmap_unmapdev((vm_offset_t)rman_get_virtual(r),
		    rman_get_size(r));
		rman_set_virtual(r, NULL);
		rman_set_bushandle(r, 0);
	}
	return (rman_deactivate_resource(r));
}

int
pci_ecam_release_resource(device_t dev, device_t child, int type, int rid,
    struct resource *r)
{
	if (type == SYS_RES_IRQ) {
		return (BUS_RELEASE_RESOURCE(device_get_parent(dev), child,
		    type, rid, r));
	}
	if (rman_get_flags(r) & RF_ACTIVE) {
		int error = bus_deactivate_resource(child, type, rid, r);
		if (error != 0)
			return (error);
	}
	return (rman_release_resource(r));
}

static device_method_t pci_ecam_methods[] = {
	/* Device interface */
	DEVMETHOD(device_probe,		pci_ecam_probe),
	DEVMETHOD(device_attach,	pci_ecam_attach),
	DEVMETHOD(device_shutdown,	bus_generic_shutdown),
	DEVMETHOD(device_suspend,	bus_generic_suspend),
	DEVMETHOD(device_resume,	bus_generic_resume),

	/* Bus interface */
	DEVMETHOD(bus_print_child,	bus_generic_print_child),
	DEVMETHOD(bus_read_ivar,	pci_ecam_read_ivar),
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
	DEVMETHOD(pcib_route_interrupt,	pci_ecam_route_interrupt),
	DEVMETHOD(pcib_alloc_msi,	pci_ecam_alloc_msi),
	DEVMETHOD(pcib_release_msi,	pci_ecam_release_msi),
	DEVMETHOD(pcib_alloc_msix,	pci_ecam_alloc_msix),
	DEVMETHOD(pcib_release_msix,	pci_ecam_release_msix),
	DEVMETHOD(pcib_map_msi,		pci_ecam_map_msi),

	DEVMETHOD_END
};

static driver_t pci_ecam_driver = {
	"pcib",
	pci_ecam_methods,
	sizeof(struct pci_ecam_softc),
};

static devclass_t pci_ecam_devclass;

DRIVER_MODULE(pci_ecam, nexus, pci_ecam_driver, pci_ecam_devclass, NULL, NULL);
