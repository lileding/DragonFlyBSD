/* Public domain. */

#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/list.h>

#include <drm/drm_device.h>
#include <drm/drm_managed.h>
#include "drm_internal.h"

struct drmm_node {
	void *p;
	size_t size;
	drmm_func_t func;
	struct list_head list;
};

void *
drmm_kmalloc(struct drm_device *dev, size_t size, int flags)
{
	void *p;
	struct drmm_node *node = kmalloc(sizeof(*node), M_DRM, flags | M_ZERO);
	if (node == NULL)
		return NULL;
	p = kmalloc(size, M_DRM, flags);
	if (p == NULL) {
		kfree(node);
		return NULL;
	}
	INIT_LIST_HEAD(&node->list);
	node->p = p;
	node->size = size;
	lockmgr(&dev->managed.lock, LK_EXCLUSIVE);
	list_add(&node->list, &dev->managed.resources);
	lockmgr(&dev->managed.lock, LK_RELEASE);
	return p;
}

void *
drmm_kzalloc(struct drm_device *dev, size_t size, int flags)
{
	void *p;
	struct drmm_node *node = kmalloc(sizeof(*node), M_DRM, flags | M_ZERO);
	if (node == NULL)
		return NULL;
	p = kzalloc(size, flags);
	if (p == NULL) {
		kfree(node);
		return NULL;
	}
	INIT_LIST_HEAD(&node->list);
	node->p = p;
	node->size = size;
	lockmgr(&dev->managed.lock, LK_EXCLUSIVE);
	list_add(&node->list, &dev->managed.resources);
	lockmgr(&dev->managed.lock, LK_RELEASE);
	return p;
}

void *
drmm_kcalloc(struct drm_device *dev, size_t n, size_t size, int flags)
{
	void *p;
	struct drmm_node *node = kmalloc(sizeof(*node), M_DRM, flags | M_ZERO);
	if (node == NULL)
		return NULL;
	p = kcalloc(n, size, flags);
	if (p == NULL) {
		kfree(node);
		return NULL;
	}
	INIT_LIST_HEAD(&node->list);
	node->p = p;
	node->size = n * size;
	lockmgr(&dev->managed.lock, LK_EXCLUSIVE);
	list_add(&node->list, &dev->managed.resources);
	lockmgr(&dev->managed.lock, LK_RELEASE);
	return p;
}

char *
drmm_kstrdup(struct drm_device *dev, const char *s, int flags)
{
	char *p;
	struct drmm_node *node = kmalloc(sizeof(*node), M_DRM, flags | M_ZERO);
	if (node == NULL)
		return NULL;
	p = kstrdup(s, M_DRM);
	if (p == NULL) {
		kfree(node);
		return NULL;
	}
	INIT_LIST_HEAD(&node->list);
	node->p = p;
	node->size = strlen(s) + 1;
	lockmgr(&dev->managed.lock, LK_EXCLUSIVE);
	list_add(&node->list, &dev->managed.resources);
	lockmgr(&dev->managed.lock, LK_RELEASE);
	return p;
}

void
drmm_kfree(struct drm_device *dev, void *p)
{
	struct drmm_node *n, *m = NULL;

	if (p == NULL)
		return;

	lockmgr(&dev->managed.lock, LK_EXCLUSIVE);
	list_for_each_entry(n, &dev->managed.resources, list) {
		if (!n->func && n->p == p) {
			list_del(&n->list);
			m = n;
			break;
		}
	}
	lockmgr(&dev->managed.lock, LK_RELEASE);

	if (m != NULL) {
		kfree(m->p);
		kfree(m);
	}
}

int
drmm_add_action(struct drm_device *dev, drmm_func_t f, void *cookie)
{
	struct drmm_node *node = kmalloc(sizeof(*node), M_DRM, M_WAITOK | M_ZERO);
	if (node == NULL)
		return -ENOMEM;
	INIT_LIST_HEAD(&node->list);
	node->func = f;
	node->p = cookie;
	lockmgr(&dev->managed.lock, LK_EXCLUSIVE);
	list_add(&node->list, &dev->managed.resources);
	lockmgr(&dev->managed.lock, LK_RELEASE);

	return 0;
}

int
drmm_add_action_or_reset(struct drm_device *dev, drmm_func_t f, void *cookie)
{
	struct drmm_node *node = kmalloc(sizeof(*node), M_DRM, M_WAITOK | M_ZERO);
	if (node == NULL) {
		f(dev, cookie);
		return -ENOMEM;
	}
	INIT_LIST_HEAD(&node->list);
	node->func = f;
	node->p = cookie;
	lockmgr(&dev->managed.lock, LK_EXCLUSIVE);
	list_add(&node->list, &dev->managed.resources);
	lockmgr(&dev->managed.lock, LK_RELEASE);

	return 0;
}

void
drm_managed_release(struct drm_device *dev)
{
	struct drmm_node *n;

	/* An action may remove another resource. Detach one at a time. */
	for (;;) {
		lockmgr(&dev->managed.lock, LK_EXCLUSIVE);
		n = list_first_entry_or_null(&dev->managed.resources, struct drmm_node, list);
		if (n)
			list_del(&n->list);
		lockmgr(&dev->managed.lock, LK_RELEASE);
		if (!n)
			break;
		if (n->func)
			n->func(dev, n->p);
		else
			kfree(n->p);
		kfree(n);
	}
}

void
drmm_add_final_kfree(struct drm_device *dev, void *p)
{
	dev->managed.final_kfree = p;
}

static void
drmm_mutex_release(struct drm_device *dev, void *cookie)
{
	lockuninit(cookie);
}

int
drmm_mutex_init(struct drm_device *dev, struct lock *lk)
{
	lockinit(lk, "drm_mm", 0, 0);
	return drmm_add_action_or_reset(dev, drmm_mutex_release, lk);
}

void
__drmm_workqueue_release(struct drm_device *dev, void *p)
{
	struct workqueue_struct *wq = p;
	destroy_workqueue(wq);
}

struct workqueue_struct *
drmm_alloc_ordered_workqueue(struct drm_device *dev, const char *fmt, int flags,
   ...)
{
	struct workqueue_struct *wq;
	char buf[128];
	va_list ap;
	int r;

	va_start(ap, flags);
	kvsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);

	wq = alloc_ordered_workqueue(buf, flags);
	if (wq == NULL)
		return ERR_PTR(-ENOMEM);
	r = drmm_add_action_or_reset(dev, __drmm_workqueue_release, wq);
	if (r)
		return ERR_PTR(r);
	return wq;
}
