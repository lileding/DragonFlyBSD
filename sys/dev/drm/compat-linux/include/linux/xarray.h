/* Public domain. */

#ifndef _LINUX_XARRAY_H
#define _LINUX_XARRAY_H

#include <linux/gfp.h>

#include <sys/tree.h>

#define XA_FLAGS_ALLOC		1
#define XA_FLAGS_ALLOC1		2
#define XA_FLAGS_LOCK_IRQ	4

/*
 * lower bits of pointer are tagged:
 * 00: pointer
 * 01: value
 * 10: internal
 */
struct xarray_entry {
	SPLAY_ENTRY(xarray_entry) entry;
	unsigned long id;
	void *ptr;
};

struct xarray {
	gfp_t		xa_flags;
	struct lock	xa_lock;
	SPLAY_HEAD(xarray_tree, xarray_entry) xa_tree;
};

#define DEFINE_XARRAY_FLAGS(name, flags)					\
	struct xarray name = { .xa_flags = (flags),			\
	    .xa_lock = LOCK_INITIALIZER(#name, 0, 0),			\
	    .xa_tree = SPLAY_INITIALIZER(&name.xa_tree) }

struct xarray_range {
	u32 start, end;
};

#define XA_LIMIT(lo, hi)	((struct xarray_range){ (lo), (hi) })

static inline struct xarray_range
xa_scalar_limit(u32 end)
{
	return XA_LIMIT(0, end ? end : UINT_MAX);
}

static inline struct xarray_range
xa_range_limit(struct xarray_range range)
{
	return range;
}

#define xa_range(r)	_Generic((r), struct xarray_range: xa_range_limit, \
			    default: xa_scalar_limit)(r)

void xa_init_flags(struct xarray *, gfp_t);
void xa_destroy(struct xarray *);
int __xa_alloc(struct xarray *, u32 *, void *, int, gfp_t);
int __xa_alloc_cyclic(struct xarray *, u32 *, void *, int, u32 *, gfp_t);
int __xa_alloc_range(struct xarray *, u32 *, void *, struct xarray_range, u32 *, gfp_t);
void *__xa_load(struct xarray *, unsigned long);
void *__xa_store(struct xarray *, unsigned long, void *, gfp_t);
void *__xa_erase(struct xarray *, unsigned long);
void *xa_get_next(struct xarray *, unsigned long *);

#define xa_for_each(xa, index, entry) \
	for (index = 0; ((entry) = xa_get_next(xa, &(index))) != NULL; index++)

#define xa_limit_32b	XA_LIMIT(0, UINT_MAX)

#define xa_lock(_xa) do {				\
		lockmgr(&(_xa)->xa_lock, LK_EXCLUSIVE);	\
	} while (0)

#define xa_unlock(_xa) do {				\
		lockmgr(&(_xa)->xa_lock, LK_RELEASE);	\
	} while (0)

#define xa_lock_irq(_xa) do {				\
		lockmgr(&(_xa)->xa_lock, LK_EXCLUSIVE);	\
	} while (0)

#define xa_unlock_irq(_xa) do {				\
		lockmgr(&(_xa)->xa_lock, LK_RELEASE);	\
	} while (0)

#define xa_lock_irqsave(_xa, _flags) do {		\
		_flags = 0;				\
		lockmgr(&(_xa)->xa_lock, LK_EXCLUSIVE);	\
	} while (0)

#define xa_unlock_irqrestore(_xa, _flags) do {		\
		(void)(_flags);				\
		lockmgr(&(_xa)->xa_lock, LK_RELEASE);	\
	} while (0)

static inline void *
xa_mk_value(unsigned long v)
{
	unsigned long r = (v << 1) | 1;
	return (void *)r;
}

static inline bool
xa_is_value(const void *e)
{
	unsigned long v = (unsigned long)e;
	return v & 1;
}

static inline unsigned long
xa_to_value(const void *e)
{
	unsigned long v = (unsigned long)e;
	return v >> 1;
}

#define XA_ERROR(x)	((struct xa_node *)(((unsigned long)x << 2) | 2))

static inline int
xa_err(const void *e)
{
	long v = (long)e;
	/* not tagged internal, not an errno */
	if ((v & 3) != 2)
		return 0;
	v >>= 2;
	if (v >= -ELAST)
		return v;
	return 0;
}

static inline bool
xa_is_err(const void *e)
{
	return xa_err(e) != 0;
}

static inline int
xa_alloc_cyclic_irq(struct xarray *xa, u32 *id, void *entry, struct xarray_range limit,
    u32 *next, gfp_t flags)
{
	int ret;

	xa_lock_irq(xa);
	ret = __xa_alloc_range(xa, id, entry, limit, next, flags);
	xa_unlock_irq(xa);
	return ret;
}

static inline int
xa_alloc(struct xarray *xa, u32 *id, void *entry, struct xarray_range limit, gfp_t gfp)
{
	u32 next = limit.start;
	int r;

	lockmgr(&xa->xa_lock, LK_EXCLUSIVE);
	r = __xa_alloc_range(xa, id, entry, limit, &next, gfp);
	lockmgr(&xa->xa_lock, LK_RELEASE);
	return r;
}

#define xa_alloc(xa, id, entry, r, flags)				\
	xa_alloc((xa), (id), (entry), xa_range(r), (flags))
#define xa_alloc_cyclic_irq(xa, id, entry, r, next, flags)		\
	xa_alloc_cyclic_irq((xa), (id), (entry), xa_range(r), (next), (flags))

static inline void *
xa_load(struct xarray *xa, unsigned long index)
{
	void *r;

	/* A caller may hold xa_lock across lookup and reference acquisition. */
	if (lockstatus(&xa->xa_lock, curthread) == LK_EXCLUSIVE)
		return __xa_load(xa, index);
	lockmgr(&xa->xa_lock, LK_EXCLUSIVE);
	r = __xa_load(xa, index);
	lockmgr(&xa->xa_lock, LK_RELEASE);
	return r;
}


static inline void *
xa_store(struct xarray *xa, unsigned long index, void *entry, gfp_t gfp)
{
	void *r;
	lockmgr(&xa->xa_lock, LK_EXCLUSIVE);
	r = __xa_store(xa, index, entry, gfp);
	lockmgr(&xa->xa_lock, LK_RELEASE);
	return r;
}

static inline void *
xa_erase(struct xarray *xa, unsigned long index)
{
	void *r;
	lockmgr(&xa->xa_lock, LK_EXCLUSIVE);
	r = __xa_erase(xa, index);
	lockmgr(&xa->xa_lock, LK_RELEASE);
	return r;
}

static inline void *
xa_store_irq(struct xarray *xa, unsigned long index, void *entry, gfp_t gfp)
{
	return xa_store(xa, index, entry, gfp);
}

static inline void *
xa_erase_irq(struct xarray *xa, unsigned long index)
{
	return xa_erase(xa, index);
}

static inline bool
xa_empty(const struct xarray *xa)
{
	return SPLAY_EMPTY(&xa->xa_tree);
}

static inline void
xa_init(struct xarray *xa)
{
	xa_init_flags(xa, 0);
}

#endif
