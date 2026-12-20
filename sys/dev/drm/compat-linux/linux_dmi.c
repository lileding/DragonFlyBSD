/*
 * Copyright (c) 2019 François Tigeot <ftigeot@wolfpond.org>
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
 */

#include <linux/types.h>
#include <linux/string.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/ctype.h>
#include <linux/dmi.h>
#include <asm/unaligned.h>

#include <sys/kernel.h>

static const char * const dmi_keys[DMI_STRING_MAX] = {
	[DMI_BIOS_VENDOR] = "smbios.bios.vendor",
	[DMI_BIOS_VERSION] = "smbios.bios.version",
	[DMI_BIOS_DATE] = "smbios.bios.reldate",
	[DMI_SYS_VENDOR] = "smbios.system.maker",
	[DMI_PRODUCT_NAME] = "smbios.system.product",
	[DMI_PRODUCT_VERSION] = "smbios.system.version",
	[DMI_PRODUCT_SERIAL] = "smbios.system.serial",
	[DMI_BOARD_VENDOR] = "smbios.planar.maker",
	[DMI_BOARD_NAME] = "smbios.planar.product",
	[DMI_BOARD_VERSION] = "smbios.planar.version",
	[DMI_BOARD_SERIAL] = "smbios.planar.serial",
	[DMI_CHASSIS_VENDOR] = "smbios.chassis.maker",
	[DMI_CHASSIS_VERSION] = "smbios.chassis.version",
	[DMI_CHASSIS_SERIAL] = "smbios.chassis.serial",
	[DMI_CHASSIS_ASSET_TAG] = "smbios.chassis.tag",
};

static char dmi_values[DMI_STRING_MAX][256];

static void
dmi_init(void *arg)
{
	for (int i = 0; i < DMI_STRING_MAX; ++i) {
		if (dmi_keys[i])
			kgetenv_string(dmi_keys[i], dmi_values[i], sizeof(dmi_values[i]));
	}
}
SYSINIT(drm_dmi, SI_SUB_DRIVERS, SI_ORDER_FIRST, dmi_init, NULL);

const char *
dmi_get_system_info(enum dmi_field f)
{
	if ((unsigned)f >= DMI_STRING_MAX || !dmi_values[f][0])
		return NULL;
	return dmi_values[f];
}

bool
dmi_match(enum dmi_field f, const char *str)
{
	const char *s = dmi_get_system_info(f);

	return s && str && strcmp(s, str) == 0;
}

const struct dmi_system_id *
dmi_first_match(const struct dmi_system_id *id)
{
	for (; id->matches[0].slot != DMI_NONE; ++id) {
		unsigned i;

		for (i = 0; i < ARRAY_SIZE(id->matches); ++i) {
			const struct dmi_strmatch *m = &id->matches[i];
			const char *s;

			if (m->slot == DMI_NONE)
				return id;
			s = dmi_get_system_info(m->slot);
			if (!s || (m->exact_match ? strcmp(s, m->substr) != 0 :
			    strstr(s, m->substr) == NULL))
				break;
		}
		if (i == ARRAY_SIZE(id->matches))
			return id;
	}
	return NULL;
}

int
dmi_check_system(const struct dmi_system_id *id)
{
	int count = 0;

	while ((id = dmi_first_match(id)) != NULL) {
		++count;
		if (id->callback && id->callback(id))
			break;
		++id;
	}
	return count;
}
