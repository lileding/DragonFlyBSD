/*
 * Copyright (c) 2014-2020 François Tigeot <ftigeot@wolfpond.org>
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

#ifndef	_LINUX_DEVICE_H_
#define	_LINUX_DEVICE_H_

#include <linux/ioport.h>
#include <linux/sysfs.h>
#include <linux/kobject.h>
#include <linux/list.h>
#include <linux/lockdep.h>
#include <linux/compiler.h>
#include <linux/types.h>
#include <linux/mutex.h>
#include <linux/pm.h>
#include <linux/atomic.h>
#include <linux/ratelimit.h>
#include <linux/gfp.h>

#include <sys/bus.h>

struct device {
	struct device	*parent;

	struct kobject kobj;

	device_t	bsddev;

	void		*driver_data;	/* for dev_set and get_drvdata */

	struct dev_pm_info power;
};

struct device_driver {
	const struct dev_pm_ops *pm;
};

struct device_node;

struct device_attribute {
	struct attribute attr;
	ssize_t (*show)(struct device *, struct device_attribute *, char *);
	ssize_t (*store)(struct device *, struct device_attribute *,
	    const char *, size_t);
};

/* Keep attribute metadata for the drivers. DragonFly has no sysfs. */
#ifdef DRM_SYSFS_METADATA_ONLY
#define DEVICE_ATTR(n, m, r, w) \
	struct device_attribute dev_attr_##n __unused = { .attr = { #n, m } }
#else
#define DEVICE_ATTR(n, m, r, w) \
	struct device_attribute dev_attr_##n __unused = { { #n, m }, r, w }
#endif
#define DEVICE_ATTR_RO(n) DEVICE_ATTR(n, 0444, n##_show, NULL)
#define DEVICE_ATTR_RW(n) DEVICE_ATTR(n, 0644, n##_show, n##_store)
#define DEVICE_ATTR_WO(n) DEVICE_ATTR(n, 0200, NULL, n##_store)

static inline int
device_create_file(struct device *dev, const struct device_attribute *attr)
{
	return 0;
}

static inline void
device_remove_file(struct device *dev, const struct device_attribute *attr)
{
}

static inline int
devm_device_add_group(struct device *dev, const struct attribute_group *group)
{
	return 0;
}

#if defined(DEBUG) || defined(DRMDEBUG)
#define	dev_dbg(dev, fmt, ...)						\
	device_printf((dev)->bsddev, "debug: " fmt, ## __VA_ARGS__)
#else
#define	dev_dbg(dev, fmt, ...) do {					\
	if (0)								\
		device_printf((dev)->bsddev, "debug: " fmt, ## __VA_ARGS__); \
} while (0)
#endif

#define	dev_err(dev, fmt, ...)						\
	device_printf((dev)->bsddev, "error: " fmt, ## __VA_ARGS__)
#define dev_err_once(dev, fmt, ...) do { \
	static int __printed; \
	if (atomic_cmpset_int(&__printed, 0, 1)) \
		dev_err(dev, fmt, ##__VA_ARGS__); \
} while (0)
#define dev_err_ratelimited(dev, fmt, ...) do { \
	static struct timeval __last; \
	static int __count; \
	if (ppsratecheck(&__last, &__count, 10)) \
		dev_err(dev, fmt, ##__VA_ARGS__); \
} while (0)
#define dev_notice_ratelimited(dev, fmt, ...) do { \
	static struct timeval __last; \
	static int __count; \
	if (ppsratecheck(&__last, &__count, 10)) \
		dev_notice(dev, fmt, ##__VA_ARGS__); \
} while (0)
#define	dev_warn(dev, fmt, ...)						\
	device_printf((dev)->bsddev, "warning: " fmt, ## __VA_ARGS__)
#define dev_warn_once(dev, fmt, ...) do {			\
	static int __warned;						\
	if (atomic_cmpset_int(&__warned, 0, 1))			\
		dev_warn(dev, fmt, ##__VA_ARGS__);			\
} while (0)
#define	dev_info(dev, fmt, ...)						\
	device_printf(((struct device *)(dev))->bsddev, "info: " fmt, ## __VA_ARGS__)
#define dev_info_once(dev, fmt, ...) do {			\
	static int __printed;					\
	if (atomic_cmpset_int(&__printed, 0, 1))		\
		dev_info(dev, fmt, ##__VA_ARGS__);		\
} while (0)
#define dev_notice(dev, fmt, ...)					\
	device_printf((dev)->bsddev, fmt, ##__VA_ARGS__)

static inline void
dev_printk(const char *level, const struct device *dev, const char *fmt, ...)
{
	__va_list ap;

	device_printf((dev)->bsddev, "%s: ", level);
	__va_start(ap, fmt);
	kprintf(fmt, ap);
	__va_end(ap);
}

static inline const char *
dev_name(const struct device *dev)
{
	return dev && dev->bsddev ? device_get_nameunit(dev->bsddev) : "drm";
}

static inline const char *
dev_driver_string(const struct device *dev)
{
	return dev && dev->bsddev ? device_get_name(dev->bsddev) : "drm";
}

static inline void
dev_set_drvdata(struct device *dev, void *data)
{
	dev->driver_data = data;
}

static inline void *
dev_get_drvdata(const struct device *dev)
{
	return dev->driver_data;
}

static inline int
dev_set_name(struct device *dev, const char *name, ...)
{
	return 0;
}

#define dev_pm_set_driver_flags(dev, flags)


#ifndef dev_err_probe
#define dev_err_probe(dev, err, fmt, ...) ({		\
	int __err = (err);				\
	if (__err != -EPROBE_DEFER)			\
		dev_err(dev, fmt, ##__VA_ARGS__);	\
	else						\
		dev_dbg(dev, fmt, ##__VA_ARGS__);	\
	__err;						\
})
#endif

#include <linux/property.h>


#ifndef NUMA_NO_NODE
#define NUMA_NO_NODE	(-1)
#endif

static inline int
dev_to_node(struct device *dev)
{
	(void)dev;
	return NUMA_NO_NODE;
}

#ifndef dev_WARN
#define dev_WARN(dev, fmt, ...)		WARN(1, fmt, ##__VA_ARGS__)
#endif

#endif	/* _LINUX_DEVICE_H_ */
