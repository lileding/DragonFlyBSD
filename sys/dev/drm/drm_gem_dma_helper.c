/* $OpenBSD: drm_gem_dma_helper.c,v 1.5 2024/12/15 11:02:59 mpi Exp $ */
/* $NetBSD: drm_gem_dma_helper.c,v 1.9 2019/11/05 23:29:28 jmcneill Exp $ */
/*-
 * Copyright (c) 2015-2017 Jared McNeill <jmcneill@invisible.ca>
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
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include <sys/param.h>
#include <linux/iosys-map.h>

#include <drm/drm_device.h>
#include <drm/drm_gem_dma_helper.h>

#include <linux/dma-mapping.h>
#include <linux/dma-buf.h>
#include <linux/slab.h>
#include <drm/drm_prime.h>
#include <drm/drm_drv.h>
#include <vm/vm_pager.h>
#include <vm/vm_page2.h>

static int
drm_dma_pager_ctor(void *handle, vm_ooffset_t size, vm_prot_t prot,
    vm_ooffset_t off, struct ucred *cred, u_short *color)
{
	struct drm_gem_object *gem = handle;

	if (off > gem->size || size > gem->size - off)
		return EINVAL;
	drm_dev_get(gem->dev);
	drm_gem_object_get(gem);
	*color = 0;
	return 0;
}

static void
drm_dma_pager_dtor(void *handle)
{
	struct drm_gem_object *gem = handle;
	struct drm_device *dev = gem->dev;

	drm_gem_object_put(gem);
	drm_dev_put(dev);
}

static int
drm_dma_pager_fault(vm_object_t vm, vm_ooffset_t off, int prot, vm_page_t *out)
{
	struct drm_gem_object *gem = vm->handle;
	struct drm_gem_dma_object *obj = to_drm_gem_dma_obj(gem);
	vm_page_t page;

	if (off >= obj->dmasize || *out)
		return VM_PAGER_BAD;
	page = PHYS_TO_VM_PAGE(obj->dma_addr + off);
	vm_page_busy_wait(page, TRUE, "drmdma");
	page->valid = VM_PAGE_BITS_ALL;
	*out = page;
	return VM_PAGER_OK;
}

static struct cdev_pager_ops drm_dma_pager_ops = {
	.cdev_pg_ctor = drm_dma_pager_ctor,
	.cdev_pg_dtor = drm_dma_pager_dtor,
	.cdev_pg_fault = drm_dma_pager_fault,
};

static const struct drm_gem_object_funcs drm_gem_dma_default_funcs = {
	.free = drm_gem_dma_free_object,
	.get_sg_table = drm_gem_dma_get_sg_table,
	.vmap = drm_gem_dma_vmap,
	.vm_ops = &drm_dma_pager_ops,
};

struct drm_gem_dma_object *
drm_gem_dma_create(struct drm_device *ddev, size_t size)
{
	struct drm_gem_dma_object *obj;

	if (!size || size > UINT32_MAX - PAGE_MASK)
		return NULL;
	size = round_page(size);
	obj = kzalloc(sizeof(*obj), GFP_KERNEL);
	if (!obj)
		return NULL;
	obj->vaddr = dma_alloc_coherent(ddev->dev, size, &obj->dma_addr, GFP_KERNEL);
	if (!obj->vaddr) {
		kfree(obj);
		return NULL;
	}
	memset(obj->vaddr, 0, size);
	obj->dmasize = size;
	obj->base.funcs = &drm_gem_dma_default_funcs;
	drm_gem_private_object_init(ddev, &obj->base, size);
	return obj;
}

static void
drm_gem_dma_obj_free(struct drm_gem_dma_object *obj)
{
	if (obj->base.import_attach)
		drm_prime_gem_destroy(&obj->base, obj->sgt);
	else
		dma_free_coherent(obj->base.dev->dev, obj->dmasize, obj->vaddr,
		    obj->dma_addr);
	kfree(obj);
}

void
drm_gem_dma_free_object(struct drm_gem_object *gem_obj)
{
	struct drm_gem_dma_object *obj = to_drm_gem_dma_obj(gem_obj);

	drm_gem_object_release(gem_obj);
	drm_gem_dma_obj_free(obj);
}

int
drm_gem_dma_dumb_create_internal(struct drm_file *file_priv,
    struct drm_device *ddev, struct drm_mode_create_dumb *args)
{
	struct drm_gem_dma_object *obj;
	uint32_t handle;
	int error;

	args->handle = 0;

	obj = drm_gem_dma_create(ddev, args->size);
	if (obj == NULL)
		return -ENOMEM;

	error = drm_gem_handle_create(file_priv, &obj->base, &handle);
	drm_gem_object_put(&obj->base);
	if (error)
		return error;

	args->handle = handle;

	return 0;
}

int
drm_gem_dma_dumb_create(struct drm_file *file_priv, struct drm_device *ddev,
    struct drm_mode_create_dumb *args)
{
	u64 pitch = (u64)args->width * (((u64)args->bpp + 7) / 8);

	if (!pitch || !args->height || pitch > UINT32_MAX ||
	    pitch * args->height > UINT32_MAX - PAGE_MASK)
		return -EINVAL;
	args->pitch = pitch;
	args->size = round_page(pitch * args->height);

	return drm_gem_dma_dumb_create_internal(file_priv, ddev, args);
}

int
drm_gem_dma_dumb_map_offset(struct drm_file *file, struct drm_device *dev,
    uint32_t handle, u64 *offset)
{
	return drm_gem_dumb_map_offset(file, dev, handle, offset);
}

struct sg_table *
drm_gem_dma_get_sg_table(struct drm_gem_object *gem_obj)
{
	struct drm_gem_dma_object *obj = to_drm_gem_dma_obj(gem_obj);
	struct sg_table *sgt = kzalloc(sizeof(*sgt), GFP_KERNEL);

	if (!sgt)
		return ERR_PTR(-ENOMEM);
	if (sg_alloc_table(sgt, 1, GFP_KERNEL)) {
		kfree(sgt);
		return ERR_PTR(-ENOMEM);
	}
	sg_set_page(sgt->sgl, (struct page *)PHYS_TO_VM_PAGE(obj->dma_addr),
	    obj->dmasize, 0);
	sg_dma_address(sgt->sgl) = obj->dma_addr;
	return sgt;
}

struct drm_gem_object *
drm_gem_dma_prime_import_sg_table(struct drm_device *ddev,
    struct dma_buf_attachment *attach, struct sg_table *sgt)
{
	/* Imported DMA addresses are not local CPU or pager mappings. */
	static const struct drm_gem_object_funcs import_funcs = {
		.free = drm_gem_dma_free_object,
	};
	struct drm_gem_dma_object *obj;
	size_t size = attach->dmabuf->size;

	if (!size || (size & PAGE_MASK) || !sgt->nents ||
	    drm_prime_get_contiguous_size(sgt) < size)
		return ERR_PTR(-EINVAL);
	obj = kzalloc(sizeof(*obj), GFP_KERNEL);
	if (!obj)
		return ERR_PTR(-ENOMEM);
	obj->base.funcs = &import_funcs;
	obj->dmasize = size;
	obj->dma_addr = sg_dma_address(sgt->sgl);
	obj->sgt = sgt;
	drm_gem_private_object_init(ddev, &obj->base, size);
	return &obj->base;
}

int
drm_gem_dma_vmap(struct drm_gem_object *gem_obj, struct iosys_map *map)
{
	struct drm_gem_dma_object *obj = to_drm_gem_dma_obj(gem_obj);

	iosys_map_set_vaddr(map, obj->vaddr);

	return 0;
}
