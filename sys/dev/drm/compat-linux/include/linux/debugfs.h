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

#ifndef _LINUX_DEBUGFS_H_
#define _LINUX_DEBUGFS_H_

#include <linux/fs.h>
#include <linux/seq_file.h>

#include <linux/types.h>
#include <linux/compiler.h>
#include <linux/err.h>

/* DragonFly has no debugfs filesystem. */
#define debugfs_create_file(name, mode, parent, data, fops) \
	((void)sizeof(parent), ERR_PTR(-ENOSYS))
#define debugfs_create_file_unsafe debugfs_create_file
#define DEFINE_SIMPLE_ATTRIBUTE DEFINE_DEBUGFS_ATTRIBUTE
#define DEFINE_DEBUGFS_ATTRIBUTE(name, getfn, setfn, fmt) \
	static const struct { \
		int (*get)(void *, u64 *); \
		int (*set)(void *, u64); \
	} name __unused = { getfn, setfn }

#define debugfs_create_bool(name, mode, parent, value) \
	((void)sizeof(parent), (void)(value))


#include <linux/atomic.h>
struct dentry;


static inline struct dentry *
debugfs_create_dir(const char *name, struct dentry *parent)
{
	(void)name;
	(void)parent;
	return NULL;
}

static inline void
debugfs_remove(struct dentry *dentry)
{
	(void)dentry;
}

static inline void
debugfs_create_atomic_t(const char *name, umode_t mode, struct dentry *parent,
			atomic_t *value)
{
	(void)name; (void)mode; (void)parent; (void)value;
}

#endif	/* _LINUX_DEBUGFS_H_ */
