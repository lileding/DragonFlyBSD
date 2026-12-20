/*
 * Copyright (c) 2015 François Tigeot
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

#ifndef _LINUX_BACKLIGHT_H_
#define _LINUX_BACKLIGHT_H_

#define BACKLIGHT_POWER_ON	0
#define BACKLIGHT_POWER_OFF	1

#include <sys/queue.h>
#include <sys/sysctl.h>

#include <linux/device.h>
#include <linux/fb.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/workqueue.h>

enum backlight_type {
	BACKLIGHT_RAW = 1,
	BACKLIGHT_PLATFORM,
	BACKLIGHT_FIRMWARE,
	BACKLIGHT_TYPE_MAX,
};

#define BACKLIGHT_SCALE_LINEAR		0
#define BACKLIGHT_SCALE_NON_LINEAR	1
#define BL_CORE_SUSPENDRESUME		0x00000001
#define BL_CORE_SUSPENDED		0x00000001
#define BACKLIGHT_UPDATE_HOTKEY		0

struct backlight_properties {
	int brightness;
	int max_brightness;
	int power;
	enum backlight_type type;
	int scale;
	int state;
};

struct backlight_device;

struct backlight_ops {
	int (*update_status)(struct backlight_device *);
	int (*get_brightness)(struct backlight_device *);
	unsigned int options;
};

struct backlight_device {
	struct backlight_properties props;
	void *data;
	const struct backlight_ops *ops;
	char name[32];
	struct work_struct update_work;
	struct sysctl_ctx_list sysctl_ctx;
	bool sysctl_registered;
	SLIST_ENTRY(backlight_device) next;
};

static inline void *
bl_get_data(struct backlight_device *bd)
{
	return bd->data;
}

static inline int
backlight_get_brightness(struct backlight_device *bd)
{
	return bd->props.brightness;
}

struct backlight_device *backlight_device_register(const char *name,
    void *parent, void *data, const struct backlight_ops *ops,
    const struct backlight_properties *props);
void backlight_device_unregister(struct backlight_device *bd);

static inline struct backlight_device *
devm_backlight_device_register(void *dev, const char *name, void *parent,
    void *data, const struct backlight_ops *ops,
    const struct backlight_properties *props)
{
	return backlight_device_register(name, dev, data, ops, props);
}

static inline int
backlight_update_status(struct backlight_device *bd)
{
	if (bd == NULL || bd->ops == NULL || bd->ops->update_status == NULL)
		return 0;
	return bd->ops->update_status(bd);
}

static inline void
backlight_force_update(struct backlight_device *bd, int reason)
{
	if (bd == NULL || bd->ops == NULL || bd->ops->get_brightness == NULL)
		return;
	bd->props.brightness = bd->ops->get_brightness(bd);
}

static inline void
backlight_device_set_brightness(struct backlight_device *bd, int level)
{
	if (bd == NULL || level < 0 || level > bd->props.max_brightness)
		return;
	bd->props.brightness = level;
	backlight_update_status(bd);
}

void backlight_schedule_update_status(struct backlight_device *bd);
int backlight_enable(struct backlight_device *bd);
int backlight_disable(struct backlight_device *bd);
struct backlight_device *backlight_device_get_by_name(const char *name);

static inline struct backlight_device *
devm_of_find_backlight(struct device *dev)
{
	return NULL;
}

#endif	/* _LINUX_BACKLIGHT_H_ */
