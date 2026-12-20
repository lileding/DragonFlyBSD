/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/bus.h>
#include <sys/lock.h>

#include <contrib/dev/acpica/source/include/acpi.h>
#include <dev/acpica/acpivar.h>

#include <linux/device.h>
#include <linux/export.h>
#include <linux/notifier.h>
#include <linux/slab.h>

/* Must match the ACPI types in compat-linux/include/linux/acpi.h. */
struct linux_acpi_buffer {
	size_t length;
	void *pointer;
};

union linux_acpi_object {
	uint32_t type;
	struct {
		uint32_t type;
		uint64_t value;
	} integer;
	struct {
		uint32_t type;
		size_t length;
		char *pointer;
	} string;
	struct {
		uint32_t type;
		size_t length;
		uint8_t *pointer;
	} buffer;
};

struct linux_acpi_object_list {
	uint32_t count;
	union linux_acpi_object *pointer;
};

void *linux_acpi_handle(struct device *dev);
uint32_t linux_acpi_evaluate_object(void *handle, const char *pathname,
    void *external_params, void *return_buffer);
uint32_t linux_acpi_get_handle(void *parent, const char *pathname,
    void **ret_handle);
uint32_t linux_acpi_get_name(void *handle, uint32_t name_type,
    void *ret_path_ptr);
uint32_t linux_acpi_get_table(const char *signature, uint32_t instance,
    void **out_table);
void linux_acpi_put_table(void *table);
const char *linux_acpi_format_exception(uint32_t status);
int linux_acpi_is_video_device(void *devh);
int register_acpi_notifier(struct notifier_block *nb);
int unregister_acpi_notifier(struct notifier_block *nb);
int acpi_target_system_state(void);

static struct lock acpi_nb_lock = LOCK_INITIALIZER("drmacpi", 0, 0);
static struct notifier_block *acpi_nb_head;

void *
linux_acpi_handle(struct device *dev)
{
	ACPI_HANDLE h;

	if (dev == NULL || dev->bsddev == NULL)
		return NULL;
	h = acpi_get_handle(dev->bsddev);
	if (h == NULL && device_get_parent(dev->bsddev) != NULL)
		h = acpi_get_handle(device_get_parent(dev->bsddev));
	return h;
}
EXPORT_SYMBOL(linux_acpi_handle);

uint32_t
linux_acpi_get_handle(void *parent, const char *pathname, void **ret_handle)
{
	ACPI_HANDLE h = NULL;
	ACPI_STATUS status;

	if (ret_handle == NULL)
		return AE_BAD_PARAMETER;

	status = AcpiGetHandle(parent, __DECONST(ACPI_STRING, pathname), &h);
	if (ACPI_SUCCESS(status))
		*ret_handle = h;
	return status;
}
EXPORT_SYMBOL(linux_acpi_get_handle);

uint32_t
linux_acpi_get_name(void *handle, uint32_t name_type, void *ret_path_ptr)
{
	struct linux_acpi_buffer *dst = ret_path_ptr;
	ACPI_BUFFER buf;
	ACPI_STATUS status;

	if (dst == NULL)
		return AE_BAD_PARAMETER;

	buf.Length = dst->length;
	buf.Pointer = dst->pointer;
	status = AcpiGetName(handle, name_type, &buf);
	dst->length = buf.Length;
	return status;
}
EXPORT_SYMBOL(linux_acpi_get_name);

static ACPI_STATUS
linux_acpi_copy_object(const ACPI_OBJECT *src, struct linux_acpi_buffer *dst)
{
	union linux_acpi_object *obj;
	size_t payload_len = 0;
	size_t total_len;

	if (src == NULL)
		return AE_ERROR;

	switch (src->Type) {
	case ACPI_TYPE_INTEGER:
		payload_len = 0;
		break;
	case ACPI_TYPE_BUFFER:
		payload_len = src->Buffer.Length;
		break;
	case ACPI_TYPE_STRING:
		payload_len = src->String.Length + 1;
		break;
	default:
		return AE_ERROR;
	}

	total_len = sizeof(*obj) + payload_len;
	if (dst->length == ACPI_ALLOCATE_BUFFER) {
		obj = kmalloc(total_len, M_DRM, M_WAITOK | M_ZERO | M_NULLOK);
		if (obj == NULL)
			return AE_NO_MEMORY;
		dst->pointer = obj;
		dst->length = total_len;
	} else {
		if (dst->pointer == NULL || dst->length < total_len) {
			dst->length = total_len;
			return AE_BUFFER_OVERFLOW;
		}
		obj = dst->pointer;
		memset(obj, 0, total_len);
		dst->length = total_len;
	}

	obj->type = src->Type;
	switch (src->Type) {
	case ACPI_TYPE_INTEGER:
		obj->integer.value = src->Integer.Value;
		break;
	case ACPI_TYPE_BUFFER:
		obj->buffer.length = src->Buffer.Length;
		obj->buffer.pointer = (uint8_t *)(obj + 1);
		if (src->Buffer.Length > 0 && src->Buffer.Pointer != NULL)
			memcpy(obj->buffer.pointer, src->Buffer.Pointer,
			    src->Buffer.Length);
		break;
	case ACPI_TYPE_STRING:
		obj->string.length = src->String.Length;
		obj->string.pointer = (char *)(obj + 1);
		if (src->String.Length > 0 && src->String.Pointer != NULL)
			memcpy(obj->string.pointer, src->String.Pointer,
			    src->String.Length);
		obj->string.pointer[src->String.Length] = '\0';
		break;
	}
	return AE_OK;
}

uint32_t
linux_acpi_evaluate_object(void *handle, const char *pathname,
    void *external_params, void *return_buffer)
{
	struct linux_acpi_object_list *params = external_params;
	struct linux_acpi_buffer *ret_buf = return_buffer;
	ACPI_OBJECT stack_args[8];
	ACPI_OBJECT *args = NULL;
	ACPI_OBJECT_LIST alist;
	ACPI_OBJECT_LIST *alist_ptr = NULL;
	ACPI_BUFFER abuf = { ACPI_ALLOCATE_BUFFER, NULL };
	ACPI_STATUS status;
	uint32_t i;

	if (params != NULL && params->count > 0) {
		if (params->count <= nitems(stack_args)) {
			args = stack_args;
		} else {
			args = kmalloc(params->count * sizeof(*args),
			    M_DRM, M_WAITOK | M_ZERO | M_NULLOK);
			if (args == NULL)
				return AE_NO_MEMORY;
		}
		for (i = 0; i < params->count; i++) {
			const union linux_acpi_object *in = &params->pointer[i];

			memset(&args[i], 0, sizeof(args[i]));
			args[i].Type = in->type;
			switch (in->type) {
			case ACPI_TYPE_INTEGER:
				args[i].Integer.Value = in->integer.value;
				break;
			case ACPI_TYPE_BUFFER:
				args[i].Buffer.Length = in->buffer.length;
				args[i].Buffer.Pointer = in->buffer.pointer;
				break;
			case ACPI_TYPE_STRING:
				args[i].String.Length = in->string.length;
				args[i].String.Pointer = in->string.pointer;
				break;
			default:
				if (args != stack_args)
					kfree(args);
				return AE_BAD_PARAMETER;
			}
		}
		alist.Count = params->count;
		alist.Pointer = args;
		alist_ptr = &alist;
	}

	status = AcpiEvaluateObject(handle, __DECONST(ACPI_STRING, pathname),
	    alist_ptr, ret_buf != NULL ? &abuf : NULL);

	if (args != NULL && args != stack_args)
		kfree(args);

	if (ACPI_FAILURE(status)) {
		if (abuf.Pointer != NULL)
			AcpiOsFree(abuf.Pointer);
		return status;
	}

	if (ret_buf != NULL) {
		if (abuf.Pointer != NULL) {
			status = linux_acpi_copy_object(abuf.Pointer, ret_buf);
			AcpiOsFree(abuf.Pointer);
		} else if (ret_buf->length == ACPI_ALLOCATE_BUFFER) {
			ret_buf->pointer = NULL;
			ret_buf->length = 0;
		}
	}

	return status;
}
EXPORT_SYMBOL(linux_acpi_evaluate_object);

uint32_t
linux_acpi_get_table(const char *signature, uint32_t instance, void **out_table)
{
	ACPI_TABLE_HEADER *hdr = NULL;
	ACPI_STATUS status;

	if (signature == NULL || out_table == NULL)
		return AE_BAD_PARAMETER;

	status = AcpiGetTable(__DECONST(char *, signature), instance, &hdr);
	if (ACPI_SUCCESS(status))
		*out_table = hdr;
	return status;
}
EXPORT_SYMBOL(linux_acpi_get_table);

void
linux_acpi_put_table(void *table)
{
	if (table != NULL)
		AcpiPutTable((ACPI_TABLE_HEADER *)table);
}
EXPORT_SYMBOL(linux_acpi_put_table);

const char *
linux_acpi_format_exception(uint32_t status)
{
	return AcpiFormatException(status);
}
EXPORT_SYMBOL(linux_acpi_format_exception);

int
linux_acpi_is_video_device(void *devh)
{
	ACPI_HANDLE h;

	if (devh == NULL)
		return 0;
	if (ACPI_FAILURE(AcpiGetHandle(devh, "_DOD", &h)) ||
	    ACPI_FAILURE(AcpiGetHandle(devh, "_DOS", &h)))
		return 0;
	return 1;
}
EXPORT_SYMBOL(linux_acpi_is_video_device);

int
register_acpi_notifier(struct notifier_block *nb)
{
	if (nb == NULL)
		return -EINVAL;
	lockmgr(&acpi_nb_lock, LK_EXCLUSIVE);
	nb->next = acpi_nb_head;
	acpi_nb_head = nb;
	lockmgr(&acpi_nb_lock, LK_RELEASE);
	return 0;
}
EXPORT_SYMBOL(register_acpi_notifier);

int
unregister_acpi_notifier(struct notifier_block *nb)
{
	struct notifier_block **pp;

	if (nb == NULL)
		return -EINVAL;
	lockmgr(&acpi_nb_lock, LK_EXCLUSIVE);
	for (pp = &acpi_nb_head; *pp != NULL; pp = &(*pp)->next) {
		if (*pp == nb) {
			*pp = nb->next;
			nb->next = NULL;
			break;
		}
	}
	lockmgr(&acpi_nb_lock, LK_RELEASE);
	return 0;
}
EXPORT_SYMBOL(unregister_acpi_notifier);

int
acpi_target_system_state(void)
{
	devclass_t dc = devclass_find("acpi");
	struct acpi_softc *sc = dc ? devclass_get_softc(dc, 0) : NULL;

	return sc ? sc->acpi_sstate : ACPI_STATE_S0;
}
EXPORT_SYMBOL(acpi_target_system_state);
