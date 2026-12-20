/*
 * Copyright (c) 2018-2020 François Tigeot <ftigeot@wolfpond.org>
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

#ifndef _LINUX_SYSFS_H_
#define _LINUX_SYSFS_H_

#include <linux/compiler.h>
#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/list.h>
#include <linux/lockdep.h>
#include <linux/atomic.h>

struct kobject;

struct attribute {
	const char *name;
	umode_t	mode;
};

struct sysfs_ops {
	ssize_t	(*show)(struct kobject *, struct attribute *,char *);
	ssize_t	(*store)(struct kobject *,struct attribute *,const char *, size_t);
};

struct bin_attribute {
	struct attribute attr;
	size_t size;
};

struct attribute_group {
	const char *name;
	struct attribute **attrs;
	const struct bin_attribute *const *bin_attrs;
	umode_t (*is_visible)(struct kobject *, struct attribute *, int);
};

#define ATTRIBUTE_GROUPS(n) \
	static const struct attribute_group n##_group __unused = { .attrs = n##_attrs }
#define BIN_ATTR(n, m, r, w, len) \
	struct bin_attribute bin_attr_##n = { { #n, m }, len }
#define sysfs_emit(buf, ...) sysfs_emit_at(buf, 0, __VA_ARGS__)

/* Like OpenBSD, allow teardown to name attributes omitted with sysfs. */
static inline int __sysfs_noop(void) { return 0; }
#define sysfs_create_file(k, a)		__sysfs_noop()
#define sysfs_remove_file(k, a)		do { } while (0)
#define sysfs_create_files(k, a)	__sysfs_noop()
#define sysfs_remove_files(k, a)	do { } while (0)
#define sysfs_create_bin_file(k, a)	__sysfs_noop()
#define sysfs_remove_bin_file(k, a)	do { } while (0)
#define sysfs_bin_attr_init(a)		do { } while (0)
#define sysfs_create_group(k, a)	__sysfs_noop()
#define sysfs_remove_group(k, a)	do { } while (0)
#define sysfs_update_group(k, a)	__sysfs_noop()

static inline int __printf(3, 4)
sysfs_emit_at(char *buf, int offset, const char *fmt, ...)
{
	va_list ap;
	int len;

	if (offset < 0 || offset >= PAGE_SIZE)
		return 0;
	va_start(ap, fmt);
	len = vscnprintf(buf + offset, PAGE_SIZE - offset, fmt, ap);
	va_end(ap);
	return len;
}

static inline int
sysfs_create_link(struct kobject *kobj, struct kobject *target, const char *name)
{
	return 0;
}

static inline void
sysfs_remove_link(struct kobject *kobj, const char *name)
{
}

#endif	/* _LINUX_SYSFS_H_ */
