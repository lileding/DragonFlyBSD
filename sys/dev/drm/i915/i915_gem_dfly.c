/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2014-2016 Intel Corporation
 */

/* DragonFly VM/GEM boundary implementations for i915. */

#include <sys/mman.h>
#include <vm/vm_map.h>
#include <vm/vm_param.h>
#include <vm/vm_extern.h>
#include <vm/vm_pager.h>
#include <linux/highmem.h>
#include <linux/mm.h>
#include <linux/shmem_fs.h>

#include "i915_drv.h"
#include "gt/shmem_utils.h"
#include "i915_vm.h"
#include "gem/i915_gem_lmem.h"
#include "gem/i915_gem_mman.h"
#include "gem/i915_gem_object.h"
#include "gem/i915_gem_region.h"

/* The native pager cannot follow migration into a local-memory BAR. */
bool
i915_dfly_mmap_needs_lmem(struct drm_i915_gem_object *obj)
{
	if (i915_gem_object_is_lmem(obj))
		return true;
	for (unsigned int i = 0; i < obj->mm.n_placements; ++i) {
		if (intel_memory_type_is_local(obj->mm.placements[i]->type))
			return true;
	}
	return false;
}

static int
i915_mmap_reference(struct drm_i915_gem_object *obj, vm_memattr_t attr,
    vm_object_t *vmp)
{
	int ret;

	ret = i915_gem_object_lock_interruptible(obj, NULL);
	if (ret)
		return ret;
	/* Direct VM mappings bypass the GEM page check on fault. */
	if (obj->mm.madv == __I915_MADV_PURGED) {
		i915_gem_object_unlock(obj);
		return -EFAULT;
	}

	/*
	 * iHD keeps a WB mapping of its AVC constant buffer while requesting
	 * a WC view.  Reuse WB only where CPU writes are coherent with the
	 * GPU.  User-selected PAT indices bypass cache_coherent tracking.
	 */
	if (attr == VM_MEMATTR_WRITE_COMBINING && !obj->pat_set_by_user &&
	    (obj->cache_coherent & I915_BO_CACHE_COHERENT_FOR_WRITE) &&
	    HAS_LLC(to_i915(obj->base.dev)) && i915_gem_object_is_shmem(obj))
		*vmp = i915_vm_reference_coherent_wc(obj->base.uao);
	else
		*vmp = i915_vm_reference(obj->base.uao, attr);
	i915_gem_object_unlock(obj);
	return *vmp ? 0 : -EBUSY;
}

int
i915_dfly_mmap_ioctl_map(struct drm_i915_gem_object *obj,
			 struct drm_i915_gem_mmap *args,
			 vm_size_t size, vm_offset_t *addrp)
{
	vm_map_t map = &curthread->td_proc->p_vmspace->vm_map;
	vm_object_t vm;
	vm_offset_t addr;
	int ret;

	if (i915_gem_object_is_readonly(obj))
		return -EACCES;
	ret = i915_mmap_reference(obj, (args->flags & I915_MMAP_WC) ?
	    VM_MEMATTR_WRITE_COMBINING : VM_MEMATTR_DEFAULT, &vm);
	if (ret)
		return ret;
	/* Keep the address hint and alignment used by DragonFly's i915. */
	addr = round_page((vm_offset_t)curthread->td_proc->p_vmspace->vm_taddr +
	    maxtsiz + maxdsiz);
	ret = vm_map_find(map, vm, NULL, args->offset, &addr, size,
	    256 * 1024, TRUE, VM_MAPTYPE_NORMAL, VM_SUBSYS_DRM_GEM,
	    VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE,
	    COWF_SHARED);
	if (ret != KERN_SUCCESS) {
		vm_object_deallocate(vm);
		return -vm_mmap_to_errno(ret);
	}
	ret = vm_map_inherit(map, addr, addr + size, VM_INHERIT_SHARE);
	if (ret != KERN_SUCCESS) {
		vm_map_remove(map, addr, addr + size);
		return -vm_mmap_to_errno(ret);
	}
	*addrp = addr;
	return 0;
}

struct uvm_object *
i915_gem_mmap(struct file *filp, vm_prot_t accessprot,
    vm_ooffset_t off, vm_size_t size)
{
	struct drm_vma_offset_node *node;
	struct drm_file *priv = filp->private_data;
	struct drm_device *dev = priv->minor->dev;
	struct drm_i915_gem_object *obj = NULL;
	struct i915_mmap_offset *mmo = NULL;
	vm_object_t vm = NULL;

	if ((off & PAGE_MASK) || !size || size > SIZE_MAX - PAGE_MASK ||
	    drm_dev_is_unplugged(dev))
		return NULL;

	drm_vma_offset_lock_lookup(dev->vma_offset_manager);
	node = drm_vma_offset_exact_lookup_locked(dev->vma_offset_manager,
	    atop(off), atop(round_page(size)));
	if (node && drm_vma_node_is_allowed(node, priv)) {
		if (node->driver_private) {
			mmo = node->driver_private;
			obj = i915_gem_object_get_rcu(mmo->obj);
		} else {
			obj = i915_gem_object_get_rcu(container_of(node,
			    struct drm_i915_gem_object, base.vma_node));
		}
	}
	drm_vma_offset_unlock_lookup(dev->vma_offset_manager);
	if (!obj)
		return NULL;

	if ((accessprot & VM_PROT_WRITE) && i915_gem_object_is_readonly(obj))
		goto out;
	if (!mmo && obj->ops->mmap_ops) {
		if (i915_dfly_mmap_needs_lmem(obj))
			goto out;
		vm = cdev_pager_allocate(&obj->base, OBJT_MGTDEVICE,
		    (struct cdev_pager_ops *)obj->ops->mmap_ops, size, accessprot,
		    0, curthread->td_ucred);
	} else if (mmo) {
		vm_memattr_t attr;

		switch (mmo->mmap_type) {
		case I915_MMAP_TYPE_WB:
			attr = VM_MEMATTR_DEFAULT;
			break;
		case I915_MMAP_TYPE_WC:
			attr = VM_MEMATTR_WRITE_COMBINING;
			break;
		case I915_MMAP_TYPE_UC:
			attr = VM_MEMATTR_UNCACHEABLE;
			break;
		default:
			goto out;
		}
		i915_mmap_reference(obj, attr, &vm);
	}
out:
	i915_gem_object_put(obj);
	return vm;
}

void
shmem_sg_free_table(struct sg_table *st, struct address_space *mapping,
		    bool dirty, bool backup,
		    struct vm_object *uao, size_t uao_size)
{
	i915_vm_unpin_pages(st, st->orig_nents, dirty, backup);
}

int
shmem_sg_alloc_table(struct drm_i915_private *i915, struct sg_table *st,
		     size_t size, struct intel_memory_region *mr,
		     struct address_space *mapping,
		     unsigned int max_segment, struct vm_object *uao)
{
	if (size > resource_size(&mr->region))
		return -ENOMEM;
	return i915_vm_pin_pages(uao, size, st);
}

int
i915_dfly_shmem_pwrite(struct drm_i915_gem_object *obj,
		       const struct drm_i915_gem_pwrite *arg)
{
	char __user *user_data = u64_to_user_ptr(arg->data_ptr);
	u64 remain = arg->size;
	loff_t pos = arg->offset;

	while (remain) {
		struct vm_page *page;
		unsigned int pg, len;
		void *addr;
		int err;

		pg = offset_in_page(pos);
		len = min_t(u64, remain, PAGE_SIZE - pg);
		page = shmem_read_mapping_page(obj->base.uao, OFF_TO_IDX(pos));
		if (IS_ERR(page))
			return PTR_ERR(page);
		addr = kmap(page);
		err = copyin(user_data, (char *)addr + pg, len);
		set_page_dirty(page);
		kunmap(page);
		put_page(page);
		if (err)
			return -EFAULT;
		user_data += len;
		pos += len;
		remain -= len;
	}
	return 0;
}

struct drm_i915_gem_object *
i915_gem_object_create_shmem_from_data(struct drm_i915_private *dev_priv,
				       const void *data, resource_size_t size)
{
	struct drm_i915_gem_object *obj;
	int err;

	GEM_WARN_ON(IS_DGFX(dev_priv));
	obj = i915_gem_object_create_shmem(dev_priv, round_up(size, PAGE_SIZE));
	if (IS_ERR(obj))
		return obj;

	GEM_BUG_ON(obj->write_domain != I915_GEM_DOMAIN_CPU);

	err = uao_write(obj->base.uao, 0, __DECONST(void *, data), size);
	if (!err)
		return obj;

	i915_gem_object_put(obj);
	return ERR_PTR(err);
}
