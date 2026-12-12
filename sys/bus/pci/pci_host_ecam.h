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

#ifndef _BUS_PCI_PCI_HOST_ECAM_H_
#define	_BUS_PCI_PCI_HOST_ECAM_H_

#include <sys/types.h>

#define	PCI_ECAM_MAX_UNITS	4
#define	PCI_ECAM_MAX_RANGES	8
#define	PCI_ECAM_MAX_IRQ_MAP	32

#define	PCI_ECAM_RANGE_IO	0x01
#define	PCI_ECAM_RANGE_MMIO32	0x02
#define	PCI_ECAM_RANGE_MMIO64	0x04
#define	PCI_ECAM_RANGE_PREFETCH	0x08

struct pci_ecam_range {
	uint32_t	flags;
	uint64_t	pci_base;
	uint64_t	cpu_base;
	uint64_t	size;
};

struct pci_ecam_irq_map {
	uint32_t	child_addr[3];
	uint32_t	child_irq;
	uint32_t	parent_irq;
};

struct pci_ecam_config {
	uint64_t		ecam_base;
	uint64_t		ecam_size;
	int			domain;
	int			bus_start;
	int			bus_end;
	int			nranges;
	struct pci_ecam_range	ranges[PCI_ECAM_MAX_RANGES];
	uint32_t		irq_map_mask[4];
	int			nirq_map;
	struct pci_ecam_irq_map	irq_map[PCI_ECAM_MAX_IRQ_MAP];
};

#ifdef _KERNEL
#include <sys/bus.h>
#include <sys/rman.h>

struct pci_ecam_softc {
	device_t		dev;
	struct pci_ecam_config	cfg;
	vm_offset_t		ecam_va;
	struct rman		pio_rman;
	struct rman		mmio32_rman;
	struct rman		mmio64_rman;
	int			has_pio;
	int			has_mmio32;
	int			has_mmio64;
};

void	pci_ecam_register_config(int unit, const struct pci_ecam_config *cfg);
void	pci_ecam_register_mcfg(uint16_t domain, uint64_t base,
	    uint8_t start_bus, uint8_t end_bus);
int	pci_ecam_find_mcfg(uint16_t domain, int bus, uint64_t *basep,
	    uint8_t *startp, uint8_t *endp);
int	pci_ecam_common_attach(device_t dev, struct pci_ecam_softc *sc);
int	pci_ecam_read_ivar(device_t dev, device_t child, int which,
	    uintptr_t *result);
int	pci_ecam_maxslots(device_t dev);
u_int32_t pci_ecam_read_config(device_t dev, u_int bus, u_int slot, u_int func,
	    u_int reg, int width);
void	pci_ecam_write_config(device_t dev, u_int bus, u_int slot, u_int func,
	    u_int reg, u_int32_t value, int width);
struct resource *pci_ecam_alloc_resource(device_t dev, device_t child,
	    int type, int *rid, u_long start, u_long end, u_long count,
	    u_int flags, int cpuid);
int	pci_ecam_activate_resource(device_t dev, device_t child, int type,
	    int rid, struct resource *r);
int	pci_ecam_deactivate_resource(device_t dev, device_t child, int type,
	    int rid, struct resource *r);
int	pci_ecam_release_resource(device_t dev, device_t child, int type,
	    int rid, struct resource *r);
int	pci_ecam_alloc_msi(device_t pcib, device_t dev, int count, int maxcount,
	    int *irqs, int cpuid);
int	pci_ecam_release_msi(device_t pcib, device_t dev, int count, int *irqs,
	    int cpuid);
int	pci_ecam_alloc_msix(device_t pcib, device_t dev, int *irq, int cpuid);
int	pci_ecam_release_msix(device_t pcib, device_t dev, int irq, int cpuid);
int	pci_ecam_map_msi(device_t pcib, device_t dev, int irq, uint64_t *addr,
	    uint32_t *data, int cpuid);
u_int32_t pci_ecam_cfgread_dom(int domain, int bus, int slot, int func,
	    int reg, int bytes);
void	pci_ecam_cfgwrite_dom(int domain, int bus, int slot, int func,
	    int reg, u_int32_t data, int bytes);
#endif

#endif /* !_BUS_PCI_PCI_HOST_ECAM_H_ */
