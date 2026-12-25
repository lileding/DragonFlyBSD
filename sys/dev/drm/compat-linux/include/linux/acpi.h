/*
 * Copyright (c) 2017-2020 François Tigeot <ftigeot@wolfpond.org>
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice unmodified, this list of conditions, and the following
 *    disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#ifndef _LINUX_ACPI_H_
#define _LINUX_ACPI_H_

#include <sys/types.h>
#include <sys/param.h>

#include <linux/errno.h>
#include <linux/ioport.h>
#include <linux/uuid.h>
#include <linux/device.h>
#include <linux/list.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>

typedef size_t acpi_size;
typedef uint32_t acpi_status;
typedef void *acpi_handle;

struct acpi_bus_event {
	const char *device_class;
	int type;
};

struct acpi_buffer {
	acpi_size length;
	void *pointer;
};

#define ACPI_ALLOCATE_BUFFER	((acpi_size)-1)

#define ACPI_STATE_S3		3
#define ACPI_TYPE_INTEGER	0x01
#define ACPI_TYPE_STRING	0x02
#define ACPI_TYPE_BUFFER	0x03
#define ACPI_TYPE_PACKAGE	0x04

union acpi_object {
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

struct acpi_object_list {
	uint32_t count;
	union acpi_object *pointer;
};

struct acpi_table_header {
	char signature[4];
	uint32_t length;
	uint8_t revision;
	uint8_t checksum;
	char oem_id[6];
	char oem_table_id[8];
	uint32_t oem_revision;
	char asl_compiler_id[4];
	uint32_t asl_compiler_revision;
};

#define ACPI_SUCCESS(x)		(!(x))
#define ACPI_FAILURE(x)		(x)
#define return_ACPI_STATUS(x)	return (x)

#define AE_OK			0x0000
#define AE_ERROR		0x0001
#define AE_NO_MEMORY		0x0004
#define AE_NOT_FOUND		0x0005
#define AE_NOT_EXIST		0x0006
#define AE_BAD_PARAMETER	0x1001

#define ACPI_FULL_PATHNAME	0
#define ACPI_ID_LEN		16

#define ACPI_VIDEO_CLASS	"video"
#define ACPI_VIDEO_NOTIFY_PROBE	0x81

#define ACPI_HANDLE(dev)	linux_acpi_handle(dev)

struct notifier_block;

acpi_handle linux_acpi_handle(struct device *dev);
acpi_status linux_acpi_evaluate_object(acpi_handle handle, const char *pathname,
    void *external_params, void *return_buffer);
acpi_status linux_acpi_get_handle(acpi_handle parent, const char *pathname,
    acpi_handle *ret_handle);
acpi_status linux_acpi_get_name(acpi_handle handle, uint32_t name_type,
    void *ret_path_ptr);
acpi_status linux_acpi_get_table(const char *signature, uint32_t instance,
    void **out_table);
void linux_acpi_put_table(void *table);
const char *linux_acpi_format_exception(acpi_status status);
int linux_acpi_is_video_device(acpi_handle devh);

static inline acpi_status
acpi_evaluate_object(acpi_handle handle, const char *pathname,
    struct acpi_object_list *external_params, struct acpi_buffer *return_buffer)
{
	return linux_acpi_evaluate_object(handle, pathname,
	    external_params, return_buffer);
}

static inline acpi_status
acpi_get_handle(acpi_handle parent, const char *pathname,
    acpi_handle *ret_handle)
{
	return linux_acpi_get_handle(parent, pathname, ret_handle);
}

static inline acpi_status
acpi_get_name(acpi_handle handle, uint32_t name_type,
    struct acpi_buffer *ret_path_ptr)
{
	return linux_acpi_get_name(handle, name_type, ret_path_ptr);
}

static inline acpi_status
acpi_get_table(const char *signature, uint32_t instance,
    struct acpi_table_header **out_table)
{
	void *tbl = NULL;
	acpi_status st = linux_acpi_get_table(signature, instance, &tbl);
	if (ACPI_SUCCESS(st))
		*out_table = tbl;
	return st;
}

static inline void
acpi_put_table(struct acpi_table_header *table)
{
	linux_acpi_put_table(table);
}

static inline const char *
acpi_format_exception(acpi_status status)
{
	return linux_acpi_format_exception(status);
}

static inline int
acpi_is_video_device(acpi_handle devh)
{
	return linux_acpi_is_video_device(devh);
}

int register_acpi_notifier(struct notifier_block *nb);
int unregister_acpi_notifier(struct notifier_block *nb);
int acpi_target_system_state(void);

#endif	/* _LINUX_ACPI_H_ */
