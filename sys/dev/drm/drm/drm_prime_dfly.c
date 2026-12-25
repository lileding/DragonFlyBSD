/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

/*
 * DragonFly native PRIME mmap and scatterlist-from-pages helpers.
 */

#include <linux/dma-buf.h>
#include <linux/export.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>

#include <drm/drm_device.h>
#include <drm/drm_drv.h>
#include <drm/drm_gem.h>
#include <drm/drm_prime.h>

struct vm_object *
drm_gem_prime_mmap(struct file *filp, vm_prot_t prot, vm_ooffset_t off,
    vm_size_t size)
{
	struct dma_buf *buf = filp->private_data;
	struct drm_gem_object *obj = buf->priv;
	vm_object_t mapping;
	int idx;

	if (!drm_dev_enter(obj->dev, &idx))
		return NULL;
	mapping = drm_gem_object_mmap(obj, prot, off, size);
	drm_dev_exit(idx);
	return mapping;
}

struct sg_table *
drm_prime_pages_to_sg(struct drm_device *dev, struct vm_page **pages,
    unsigned int nr_pages)
{
	struct sg_table *sgt = kzalloc(sizeof(*sgt), GFP_KERNEL);
	int error;

	(void)dev;
	if (!sgt)
		return ERR_PTR(-ENOMEM);
	error = sg_alloc_table_from_pages(sgt, pages, nr_pages, 0,
	    (unsigned long)nr_pages << PAGE_SHIFT, GFP_KERNEL);
	if (error) {
		kfree(sgt);
		return ERR_PTR(error);
	}
	return sgt;
}
EXPORT_SYMBOL(drm_prime_pages_to_sg);
