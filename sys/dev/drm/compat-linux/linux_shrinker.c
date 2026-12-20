/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

/* Run DRM reclaim in a sleepable worker, outside the pageout daemon. */
#include <linux/shrinker.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <vm/vm_page2.h>

struct drm_shrinker {
	struct shrinker shrinker;
	struct delayed_work work;
};

static void
drm_shrink_work(struct work_struct *work)
{
	struct drm_shrinker *ds = container_of(to_delayed_work(work),
	    struct drm_shrinker, work);
	struct shrinker *s = &ds->shrinker;
	struct shrink_control sc = {};
	long deficit = vm_paging_target1_count();

	if (deficit > 0) {
		unsigned long count = s->count_objects(s, &sc);

		/* Keep the previous i915 limit of 4096 pages per pass. */
		if (count && count != SHRINK_EMPTY) {
			sc.nr_to_scan = min_t(long, deficit, 4096);
			s->scan_objects(s, &sc);
		}
	}
	schedule_delayed_work(&ds->work, hz);
}

struct shrinker *
shrinker_alloc(u_int flags, const char *format, ...)
{
	struct drm_shrinker *ds;

	ds = kzalloc(sizeof(*ds), GFP_KERNEL);
	if (!ds)
		return NULL;
	ds->shrinker.seeks = DEFAULT_SEEKS;
	INIT_DELAYED_WORK(&ds->work, drm_shrink_work);
	return &ds->shrinker;
}

void
shrinker_register(struct shrinker *s)
{
	struct drm_shrinker *ds = container_of(s, struct drm_shrinker, shrinker);

	schedule_delayed_work(&ds->work, hz);
}

void
shrinker_free(struct shrinker *s)
{
	struct drm_shrinker *ds;

	if (!s)
		return;
	ds = container_of(s, struct drm_shrinker, shrinker);
	cancel_delayed_work_sync(&ds->work);
	destroy_delayed_work_on_stack(&ds->work);
	kfree(ds);
}
