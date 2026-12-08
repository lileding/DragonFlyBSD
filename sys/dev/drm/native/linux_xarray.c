/* SPDX-License-Identifier: BSD-2-Clause */
#include <linux/slab.h>
#include <linux/xarray.h>

static int
xa_compare(struct xarray_entry *a, struct xarray_entry *b)
{
	return (a->id > b->id) - (a->id < b->id);
}

SPLAY_PROTOTYPE(xarray_tree, xarray_entry, entry, xa_compare);
SPLAY_GENERATE(xarray_tree, xarray_entry, entry, xa_compare);

void
xa_init_flags(struct xarray *xa, gfp_t flags)
{
	xa->xa_flags = flags;
	lockinit(&xa->xa_lock, "drmxa", 0, 0);
	SPLAY_INIT(&xa->xa_tree);
}

void
xa_destroy(struct xarray *xa)
{
	struct xarray_entry *e;

	while ((e = SPLAY_ROOT(&xa->xa_tree)) != NULL) {
		SPLAY_REMOVE(xarray_tree, &xa->xa_tree, e);
		kfree(e);
	}
	lockuninit(&xa->xa_lock);
}

static struct xarray_entry *
xa_find_entry(struct xarray *xa, unsigned long index)
{
	struct xarray_entry key = { .id = index };

	return SPLAY_FIND(xarray_tree, &xa->xa_tree, &key);
}

void *
__xa_load(struct xarray *xa, unsigned long index)
{
	struct xarray_entry *e = xa_find_entry(xa, index);

	return e ? e->ptr : NULL;
}

void *
__xa_erase(struct xarray *xa, unsigned long index)
{
	struct xarray_entry *e = xa_find_entry(xa, index);
	void *old;

	if (!e)
		return NULL;
	old = e->ptr;
	SPLAY_REMOVE(xarray_tree, &xa->xa_tree, e);
	kfree(e);
	return old;
}

void *
__xa_store(struct xarray *xa, unsigned long index, void *entry, gfp_t flags)
{
	struct xarray_entry *e;
	void *old;

	if (!entry)
		return __xa_erase(xa, index);
	e = xa_find_entry(xa, index);
	if (e) {
		old = e->ptr;
		e->ptr = entry;
		return old;
	}
	e = kmalloc(sizeof(*e), M_DRM, flags | M_NULLOK);
	if (!e)
		return XA_ERROR(-ENOMEM);
	e->id = index;
	e->ptr = entry;
	SPLAY_INSERT(xarray_tree, &xa->xa_tree, e);
	return NULL;
}

/* Iterate by key. The caller may erase the returned entry before advancing. */
void *
xa_get_next(struct xarray *xa, unsigned long *index)
{
	struct xarray_entry *e, *best = NULL;
	void *result = NULL;

	lockmgr(&xa->xa_lock, LK_EXCLUSIVE);
	e = SPLAY_ROOT(&xa->xa_tree);
	while (e) {
		if (e->id < *index) {
			e = SPLAY_RIGHT(e, entry);
		} else {
			best = e;
			e = SPLAY_LEFT(e, entry);
		}
	}
	if (best) {
		*index = best->id;
		result = best->ptr;
	}
	lockmgr(&xa->xa_lock, LK_RELEASE);
	return result;
}

int
__xa_alloc_cyclic(struct xarray *xa, u32 *id, void *entry, int limit,
    u32 *next, gfp_t flags)
{
	u32 first = !!(xa->xa_flags & XA_FLAGS_ALLOC1);
	u32 last = limit ? (u32)limit : UINT_MAX;
	u32 start = *next < first || *next > last ? first : *next;
	u32 candidate = start;
	int error;

	if (!entry)
		return -EINVAL;
	while (xa_find_entry(xa, candidate)) {
		candidate = candidate == last ? first : candidate + 1;
		if (candidate == start)
			return -EBUSY;
	}
	error = xa_err(__xa_store(xa, candidate, entry, flags));
	if (error)
		return error;
	*id = candidate;
	*next = candidate == last ? first : candidate + 1;
	return candidate < start;
}

int
__xa_alloc(struct xarray *xa, u32 *id, void *entry, int limit, gfp_t flags)
{
	u32 next = 0;

	return __xa_alloc_cyclic(xa, id, entry, limit, &next, flags);
}
