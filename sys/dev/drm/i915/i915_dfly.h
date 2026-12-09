/* DragonFly build environment for the imported i915 sources. */
#ifndef _I915_DFLY_H_
#define _I915_DFLY_H_

#include "../kconfig.h"
#define I915 1

/* Keep globaldata's forward declaration separate from i915's enum pipe. */
#define pipe dfly_pipe
#include <sys/globaldata.h>
#undef pipe

#include <linux/build_bug.h>
#include <linux/string_choices.h>
#include <linux/random.h>

/* Both Linux mutexes and spinlock_t use lockmgr in the DRM port. */
#define rw_init(l, name)	lockinit((l), (name), 0, 0)
#define mtx_init(l, ipl)	lockinit((l), "i915", 0, 0)
#define noinline_for_stack	__noinline
#define might_alloc(flags)	might_sleep_if(gfpflags_allow_blocking(flags))
#define drm_msleep(ms)		msleep(ms)

#endif
