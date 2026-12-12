/*-
 * Copyright (c) 2004 Marcel Moolenaar
 * Copyright (c) 2001 Doug Rabson
 * Copyright (c) 2016 The FreeBSD Foundation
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
 * ARE DISCLAIMED. IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include <sys/param.h>
#include <sys/efi.h>
#include <sys/kernel.h>
#include <sys/linker.h>
#include <sys/lock.h>
#include <sys/module.h>
#include <sys/systm.h>

#include <machine/efi.h>
#include <machine/metadata.h>
#include <machine/vmparam.h>

static struct efi_systbl *efi_systbl;
static struct efi_cfgtbl *efi_cfgtbl;
static struct efi_rt *efi_runtime;
static struct lock efi_lock = LOCK_INITIALIZER("efirt", 0, 0);

static const int efi_status2err[25] = {
	0,		/* EFI_SUCCESS */
	ENOEXEC,	/* EFI_LOAD_ERROR */
	EINVAL,		/* EFI_INVALID_PARAMETER */
	ENOSYS,		/* EFI_UNSUPPORTED */
	EMSGSIZE,	/* EFI_BAD_BUFFER_SIZE */
	EOVERFLOW,	/* EFI_BUFFER_TOO_SMALL */
	EBUSY,		/* EFI_NOT_READY */
	EIO,		/* EFI_DEVICE_ERROR */
	EROFS,		/* EFI_WRITE_PROTECTED */
	EAGAIN,		/* EFI_OUT_OF_RESOURCES */
	EIO,		/* EFI_VOLUME_CORRUPTED */
	ENOSPC,		/* EFI_VOLUME_FULL */
	ENXIO,		/* EFI_NO_MEDIA */
	ESTALE,		/* EFI_MEDIA_CHANGED */
	ENOENT,		/* EFI_NOT_FOUND */
	EACCES,		/* EFI_ACCESS_DENIED */
	ETIMEDOUT,	/* EFI_NO_RESPONSE */
	EADDRNOTAVAIL,	/* EFI_NO_MAPPING */
	ETIMEDOUT,	/* EFI_TIMEOUT */
	EDOOFUS,	/* EFI_NOT_STARTED */
	EALREADY,	/* EFI_ALREADY_STARTED */
	ECANCELED,	/* EFI_ABORTED */
	EPROTO,		/* EFI_ICMP_ERROR */
	EPROTO,		/* EFI_TFTP_ERROR */
	EPROTO		/* EFI_PROTOCOL_ERROR */
};

static int
efi_status_to_errno(efi_status status)
{
	u_long code;

	if (status == 0)
		return (0);
	code = (u_long)(status & 0x3fffffffffffffffUL);
	return (code < nitems(efi_status2err) ? efi_status2err[code] : EDOOFUS);
}

static int
efi_init(void)
{
	struct efi_map_header *map;
	struct efi_systbl *st;
	caddr_t kmdp;
	int error;

	if (!efi_systbl_phys || !PHYS_IN_DMAP(efi_systbl_phys))
		return (ENXIO);
	st = (struct efi_systbl *)PHYS_TO_DMAP(efi_systbl_phys);
	if (st->st_hdr.th_sig != EFI_SYSTBL_SIG || !st->st_rt ||
	    !PHYS_IN_DMAP(st->st_rt))
		return (ENXIO);

	kmdp = preload_search_by_type("elf kernel");
	if (kmdp == NULL)
		kmdp = preload_search_by_type("elf64 kernel");
	if (kmdp == NULL)
		return (ENXIO);
	map = (struct efi_map_header *)preload_search_info(kmdp,
	    MODINFO_METADATA | MODINFOMD_EFI_MAP);
	if (map == NULL || map->descriptor_size < sizeof(struct efi_md) ||
	    map->memory_size % map->descriptor_size != 0)
		return (ENXIO);
	error = efi_create_1t1_map(map);
	if (error)
		return (error);

	efi_systbl = st;
	if (st->st_cfgtbl && PHYS_IN_DMAP(st->st_cfgtbl))
		efi_cfgtbl = (struct efi_cfgtbl *)PHYS_TO_DMAP(st->st_cfgtbl);
	efi_runtime = (struct efi_rt *)PHYS_TO_DMAP(st->st_rt);
	kprintf("efi0: UEFI Runtime Services initialized (systbl=%#lx rt=%#lx)\n",
	    (u_long)efi_systbl_phys, (u_long)st->st_rt);
	return (0);
}

int
efi_get_table(struct uuid *uuid, void **ptr)
{
	struct efi_cfgtbl *ct;
	u_long count;

	if (efi_cfgtbl == NULL || efi_systbl == NULL)
		return (ENXIO);
	count = efi_systbl->st_entries;
	ct = efi_cfgtbl;
	while (count--) {
		if (bcmp(&ct->ct_uuid, uuid, sizeof(*uuid)) == 0) {
			vm_paddr_t pa = (vm_paddr_t)(uintptr_t)ct->ct_data;

			if (!PHYS_IN_DMAP(pa))
				return (ENXIO);
			*ptr = (void *)PHYS_TO_DMAP(pa);
			return (0);
		}
		ct++;
	}
	return (ENOENT);
}

static int
efi_call_enter(void)
{
	lockmgr(&efi_lock, LK_EXCLUSIVE);
	if (efi_runtime == NULL) {
		lockmgr(&efi_lock, LK_RELEASE);
		return (ENXIO);
	}
	efi_enter();
	return (0);
}

static int
efi_call_leave(efi_status status)
{
	efi_leave();
	lockmgr(&efi_lock, LK_RELEASE);
	return (efi_status_to_errno(status));
}

int
efi_get_time(struct efi_tm *tm)
{
	efi_status status;
	int error;

	error = efi_call_enter();
	if (error != 0)
		return (error);
	status = efi_runtime->rt_gettime(tm, NULL);
	return (efi_call_leave(status));
}

int
efi_set_time(struct efi_tm *tm)
{
	efi_status status;
	int error;

	error = efi_call_enter();
	if (error != 0)
		return (error);
	status = efi_runtime->rt_settime(tm);
	return (efi_call_leave(status));
}

int
efi_var_get(uint16_t *name, struct uuid *vendor, uint32_t *attrib,
    size_t *datasize, void *data)
{
	efi_status status;
	u_long sz;
	int error;

	sz = (datasize != NULL) ? (u_long)*datasize : 0;
	error = efi_call_enter();
	if (error != 0)
		return (error);
	status = efi_runtime->rt_getvar((efi_char *)name, vendor, attrib,
	    &sz, data);
	error = efi_call_leave(status);
	if (datasize != NULL)
		*datasize = (size_t)sz;
	return (error);
}

int
efi_var_nextname(size_t *namesize, uint16_t *name, struct uuid *vendor)
{
	efi_status status;
	u_long sz;
	int error;

	sz = (namesize != NULL) ? (u_long)*namesize : 0;
	error = efi_call_enter();
	if (error != 0)
		return (error);
	status = efi_runtime->rt_scanvar(&sz, (efi_char *)name, vendor);
	error = efi_call_leave(status);
	if (namesize != NULL)
		*namesize = (size_t)sz;
	return (error);
}

int
efi_var_set(uint16_t *name, struct uuid *vendor, uint32_t attrib,
    size_t datasize, void *data)
{
	efi_status status;
	int error;

	error = efi_call_enter();
	if (error != 0)
		return (error);
	status = efi_runtime->rt_setvar((efi_char *)name, vendor, attrib,
	    (u_long)datasize, data);
	return (efi_call_leave(status));
}

static int
efirt_modevents(module_t m __unused, int event, void *arg __unused)
{
	int error;

	switch (event) {
	case MOD_LOAD:
		error = efi_init();
		if (error == ENXIO)
			return (0);
		return (error);

	case MOD_UNLOAD:
		lockmgr(&efi_lock, LK_EXCLUSIVE);
		efi_runtime = NULL;
		efi_systbl = NULL;
		efi_cfgtbl = NULL;
		efi_destroy_1t1_map();
		lockmgr(&efi_lock, LK_RELEASE);
		return (0);

	case MOD_SHUTDOWN:
		return (0);

	default:
		return (EOPNOTSUPP);
	}
}

static moduledata_t efirt_moddata = {
	.name = "efirt",
	.evhand = efirt_modevents,
	.priv = NULL,
};

DECLARE_MODULE(efirt, efirt_moddata, SI_SUB_DRIVERS, SI_ORDER_FIRST);
MODULE_VERSION(efirt, 1);
