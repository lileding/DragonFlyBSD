/*-
 * Copyright (c) 2022 Colin Percival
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
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/limits.h>
#include <sys/machintr.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/queue.h>
#include <sys/rman.h>

#include "virtio_mmio.h"

struct vtmmio_kenv_child {
	SLIST_ENTRY(vtmmio_kenv_child)	link;
	device_t			dev;
};

static SLIST_HEAD(, vtmmio_kenv_child) vtmmio_kenv_children =
    SLIST_HEAD_INITIALIZER(vtmmio_kenv_children);
static bool vtmmio_kenv_identified;

static bool
vtmmio_parse_ulong(const char *s, char **endp, unsigned long *valp)
{
	unsigned long val;
	char *end;

	if (s[0] < '0' || s[0] > '9')
		return (false);
	val = strtoul(s, &end, 0);
	if (end == s || val == ULONG_MAX)
		return (false);
	*endp = end;
	*valp = val;
	return (true);
}

/* Probe MMIO header via nexus before creating a child device. */
static int
vtmmio_probe_mmio_version(device_t parent, u_long baseaddr, u_long sz,
    uint32_t *versionp)
{
	struct resource *res;
	uint32_t magic, version, devid;
	int rid;

	rid = 0;
	res = BUS_ALLOC_RESOURCE(parent, parent, SYS_RES_MEMORY, &rid,
	    baseaddr, baseaddr + sz - 1, sz, 0, -1);
	if (res == NULL)
		return (EBUSY);
	if (BUS_ACTIVATE_RESOURCE(parent, parent, SYS_RES_MEMORY, rid, res) != 0) {
		BUS_RELEASE_RESOURCE(parent, parent, SYS_RES_MEMORY, rid, res);
		return (ENXIO);
	}

	magic = bus_read_4(res, VIRTIO_MMIO_MAGIC_VALUE);
	version = bus_read_4(res, VIRTIO_MMIO_VERSION);
	devid = bus_read_4(res, VIRTIO_MMIO_DEVICE_ID);

	BUS_DEACTIVATE_RESOURCE(parent, parent, SYS_RES_MEMORY, rid, res);
	BUS_RELEASE_RESOURCE(parent, parent, SYS_RES_MEMORY, rid, res);

	if (magic != VIRTIO_MMIO_MAGIC_VIRT) {
		if (bootverbose)
			kprintf("virtio_mmio: %#lx bad magic %#x\n",
			    baseaddr, magic);
		return (ENXIO);
	}
	if (version != 1 && version != 2) {
		if (bootverbose)
			kprintf("virtio_mmio: %#lx unsupported version %u\n",
			    baseaddr, version);
		return (ENXIO);
	}
	if (devid == 0)
		return (ENOENT);

	*versionp = version;
	return (0);
}

/* Parse <size>@<baseaddr>:<irq>[:<unit>] and add a typed child on nexus. */
static void
vtmmio_parsearg(device_t parent, const char *arg)
{
	struct vtmmio_kenv_child *kc;
	device_t child;
	const char *drvname;
	char *p;
	unsigned long sz, baseaddr, irq, unit;
	uint32_t version;
	unsigned int shift;
	bool has_unit;

	/* <size> */
	if (!vtmmio_parse_ulong(arg, &p, &sz) || sz == 0)
		goto bad;
	shift = 0;
	switch (*p) {
	case 'E': case 'e': shift = 60; p++; break;
	case 'P': case 'p': shift = 50; p++; break;
	case 'T': case 't': shift = 40; p++; break;
	case 'G': case 'g': shift = 30; p++; break;
	case 'M': case 'm': shift = 20; p++; break;
	case 'K': case 'k': shift = 10; p++; break;
	default: break;
	}
	if (shift != 0) {
		if (sz > (ULONG_MAX >> shift))
			goto bad;
		sz <<= shift;
	}
	if (sz < VIRTIO_MMIO_CONFIG)
		goto bad;

	/* @<baseaddr> */
	if (*p++ != '@' || !vtmmio_parse_ulong(p, &p, &baseaddr) ||
	    baseaddr == 0 || baseaddr > ULONG_MAX - (sz - 1))
		goto bad;

	/* :<irq> */
	if (*p++ != ':' || !vtmmio_parse_ulong(p, &p, &irq) ||
	    irq == 0 || irq > INT_MAX)
		goto bad;

	/* Optionally, :<unit> (unit 0 is valid). */
	has_unit = false;
	unit = 0;
	if (*p != '\0') {
		if (*p++ != ':' || !vtmmio_parse_ulong(p, &p, &unit) ||
		    unit > INT_MAX)
			goto bad;
		has_unit = true;
	}
	if (*p != '\0')
		goto bad;

	if (vtmmio_probe_mmio_version(parent, baseaddr, sz, &version) != 0)
		return;

	drvname = (version == 2) ? "virtio_mmio_modern" : "virtio_mmio";
	child = BUS_ADD_CHILD(parent, parent, 0, drvname,
	    has_unit ? (int)unit : -1);
	if (child == NULL)
		return;

	bus_set_resource(child, SYS_RES_MEMORY, 0, baseaddr, sz, -1);
	/*
	 * The x86 nexus keeps a per-CPU IRQ rman and rejects a -1 cpuid, so
	 * route the GSI to whichever CPU the interrupt ABI assigns to it.
	 */
	bus_set_resource(child, SYS_RES_IRQ, 0, irq, 1,
	    machintr_legacy_intr_cpuid(irq));

	kc = kmalloc(sizeof(*kc), M_DEVBUF, M_WAITOK);
	kc->dev = child;
	SLIST_INSERT_HEAD(&vtmmio_kenv_children, kc, link);
	return;

bad:
	kprintf("Error parsing hw.virtio.mmio.device parameter: %s\n", arg);
}

static void
vtmmio_kenv_identify(driver_t *driver __unused, device_t parent)
{
	char name[32];
	char *val;
	size_t n;

	if (vtmmio_kenv_identified)
		return;
	vtmmio_kenv_identified = true;

	if ((val = kgetenv("hw.virtio.mmio.device")) == NULL)
		return;
	vtmmio_parsearg(parent, val);
	kfreeenv(val);

	for (n = 1; n <= 9999; n++) {
		ksnprintf(name, sizeof(name), "hw.virtio.mmio.device_%zu", n);
		if ((val = kgetenv(name)) == NULL)
			return;
		vtmmio_parsearg(parent, val);
		kfreeenv(val);
	}
}

static device_method_t vtmmio_kenv_methods[] = {
	DEVMETHOD(device_identify,	vtmmio_kenv_identify),
	DEVMETHOD_END
};

static driver_t vtmmio_kenv_driver = {
	"virtio_mmio_kenv",
	vtmmio_kenv_methods,
	1
};

static devclass_t vtmmio_kenv_devclass;

static int
vtmmio_kenv_modevent(module_t mod __unused, int type, void *arg __unused)
{
	struct vtmmio_kenv_child *kc;
	device_t child, parent;
	int error;

	if (type != MOD_UNLOAD)
		return (0);

	/*
	 * Detach all identify-created children before removing any of their
	 * resources so an EBUSY veto leaves active devices intact.
	 */
	SLIST_FOREACH(kc, &vtmmio_kenv_children, link) {
		error = device_detach(kc->dev);
		if (error != 0)
			return (error);
	}

	while ((kc = SLIST_FIRST(&vtmmio_kenv_children)) != NULL) {
		child = kc->dev;
		parent = device_get_parent(child);
		bus_delete_resource(child, SYS_RES_MEMORY, 0);
		bus_delete_resource(child, SYS_RES_IRQ, 0);
		error = device_delete_child(parent, child);
		if (error != 0)
			return (error);
		SLIST_REMOVE_HEAD(&vtmmio_kenv_children, link);
		kfree(kc, M_DEVBUF);
	}

	vtmmio_kenv_identified = false;
	return (0);
}

DRIVER_MODULE(virtio_mmio_kenv, nexus, vtmmio_kenv_driver, vtmmio_kenv_devclass,
    vtmmio_kenv_modevent, NULL);
