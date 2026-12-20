/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/queue.h>
#include <sys/sysctl.h>

#include <linux/backlight.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/slab.h>

static struct lock backlight_lock = LOCK_INITIALIZER("drmbl", 0, 0);
static SLIST_HEAD(, backlight_device) backlight_device_list =
    SLIST_HEAD_INITIALIZER(backlight_device_list);
static struct backlight_device *primary_backlight;

static int
sysctl_backlight_max(SYSCTL_HANDLER_ARGS)
{
	struct backlight_device *bd = arg1;
	int val = bd->props.max_brightness;

	return sysctl_handle_int(oidp, &val, 0, req);
}

static int
sysctl_backlight_level(SYSCTL_HANDLER_ARGS)
{
	struct backlight_device *bd = arg1;
	int err, val;

	if (bd->ops != NULL && bd->ops->get_brightness != NULL) {
		val = bd->ops->get_brightness(bd);
		if (val < 0)
			val = bd->props.brightness;
	} else {
		val = bd->props.brightness;
	}

	err = sysctl_handle_int(oidp, &val, 0, req);
	if (err != 0 || req->newptr == NULL)
		return err;

	if (val < 0 || val > bd->props.max_brightness)
		return EINVAL;

	bd->props.brightness = val;
	if (bd->ops != NULL && bd->ops->update_status != NULL) {
		err = bd->ops->update_status(bd);
		if (err < 0)
			return -err;
	}

	return 0;
}

static void
backlight_sysctl_attach(struct backlight_device *bd)
{
	sysctl_ctx_init(&bd->sysctl_ctx);
	SYSCTL_ADD_PROC(&bd->sysctl_ctx, SYSCTL_STATIC_CHILDREN(_hw),
	    OID_AUTO, "backlight_max",
	    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_ANYBODY,
	    bd, 0, sysctl_backlight_max, "I", "Max backlight level");
	SYSCTL_ADD_PROC(&bd->sysctl_ctx, SYSCTL_STATIC_CHILDREN(_hw),
	    OID_AUTO, "backlight_level",
	    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY,
	    bd, 0, sysctl_backlight_level, "I", "Backlight level");
	bd->sysctl_registered = true;
}

static void
backlight_sysctl_detach(struct backlight_device *bd)
{
	if (bd->sysctl_registered) {
		sysctl_ctx_free(&bd->sysctl_ctx);
		bd->sysctl_registered = false;
	}
}

static void
backlight_do_update_status(struct work_struct *work)
{
	struct backlight_device *bd =
	    container_of(work, struct backlight_device, update_work);

	backlight_update_status(bd);
}

struct backlight_device *
backlight_device_register(const char *name, void *parent, void *data,
    const struct backlight_ops *ops, const struct backlight_properties *props)
{
	struct backlight_device *bd;
	bool attach_sysctl = false;

	if (ops == NULL || props == NULL)
		return ERR_PTR(-EINVAL);

	bd = kzalloc(sizeof(*bd), GFP_KERNEL);
	if (bd == NULL)
		return ERR_PTR(-ENOMEM);

	bd->ops = ops;
	bd->props = *props;
	bd->data = data;
	strlcpy(bd->name, name != NULL ? name : "backlight", sizeof(bd->name));
	INIT_WORK(&bd->update_work, backlight_do_update_status);

	lockmgr(&backlight_lock, LK_EXCLUSIVE);
	SLIST_INSERT_HEAD(&backlight_device_list, bd, next);
	if (primary_backlight == NULL) {
		primary_backlight = bd;
		attach_sysctl = true;
	}
	lockmgr(&backlight_lock, LK_RELEASE);

	if (attach_sysctl)
		backlight_sysctl_attach(bd);

	return bd;
}
EXPORT_SYMBOL(backlight_device_register);

void
backlight_device_unregister(struct backlight_device *bd)
{
	struct backlight_device *next_primary = NULL;

	if (IS_ERR_OR_NULL(bd))
		return;

	backlight_sysctl_detach(bd);
	cancel_work_sync(&bd->update_work);

	lockmgr(&backlight_lock, LK_EXCLUSIVE);
	SLIST_REMOVE(&backlight_device_list, bd, backlight_device, next);
	if (primary_backlight == bd) {
		primary_backlight = SLIST_FIRST(&backlight_device_list);
		next_primary = primary_backlight;
	}
	lockmgr(&backlight_lock, LK_RELEASE);

	if (next_primary != NULL)
		backlight_sysctl_attach(next_primary);

	kfree(bd);
}
EXPORT_SYMBOL(backlight_device_unregister);

void
backlight_schedule_update_status(struct backlight_device *bd)
{
	if (IS_ERR_OR_NULL(bd))
		return;
	schedule_work(&bd->update_work);
}
EXPORT_SYMBOL(backlight_schedule_update_status);

int
backlight_enable(struct backlight_device *bd)
{
	if (IS_ERR_OR_NULL(bd))
		return 0;

	bd->props.power = BACKLIGHT_POWER_ON;
	return backlight_update_status(bd);
}
EXPORT_SYMBOL(backlight_enable);

int
backlight_disable(struct backlight_device *bd)
{
	if (IS_ERR_OR_NULL(bd))
		return 0;

	bd->props.power = BACKLIGHT_POWER_OFF;
	return backlight_update_status(bd);
}
EXPORT_SYMBOL(backlight_disable);

struct backlight_device *
backlight_device_get_by_name(const char *name)
{
	struct backlight_device *bd;

	if (name == NULL)
		return NULL;

	lockmgr(&backlight_lock, LK_EXCLUSIVE);
	SLIST_FOREACH(bd, &backlight_device_list, next) {
		if (strcmp(name, bd->name) == 0) {
			lockmgr(&backlight_lock, LK_RELEASE);
			return bd;
		}
	}
	lockmgr(&backlight_lock, LK_RELEASE);

	return NULL;
}
EXPORT_SYMBOL(backlight_device_get_by_name);
