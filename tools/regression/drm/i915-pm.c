/* SPDX-License-Identifier: MIT */
/* Exercise the real i915 reference and timer paths without touching hardware. */
#include "i915_drv.h"

int probe_i915_pm(void);

static bool
counts(struct intel_runtime_pm *rpm, int raw, int locks)
{
	int value = atomic_read(&rpm->wakeref_count);

	return intel_rpm_raw_wakeref_count(value) == raw &&
	    intel_rpm_wakelock_count(value) == locks;
}

int
probe_i915_pm(void)
{
	static struct drm_i915_private i915;
	static struct device dev;
	struct intel_runtime_pm *rpm = &i915.runtime_pm;
	struct intel_wakeref_auto *auto_ref = &rpm->userfault_wakeref;
	intel_wakeref_t raw, active, nested;
	bool ok;
	int i;

	i915.drm.dev = &dev;
	intel_runtime_pm_init_early(rpm);
	intel_runtime_pm_enable(rpm);
	ok = rpm->kdev == &dev && !rpm->available &&
	    !intel_runtime_pm_suspended(rpm) && counts(rpm, 0, 0);
	raw = intel_runtime_pm_get_raw(rpm);
	ok &= raw && counts(rpm, 1, 0);
	active = intel_runtime_pm_get(rpm);
	nested = intel_runtime_pm_get_noresume(rpm);
	ok &= active && nested && counts(rpm, 3, 2);
	intel_runtime_pm_put(rpm, nested);
	intel_runtime_pm_put_raw(rpm, raw);
	ok &= counts(rpm, 1, 1);

	for (i = 0; i < 64; i++) {
		intel_wakeref_auto(auto_ref, hz);
		intel_wakeref_auto(auto_ref, 2 * hz);
		ok &= counts(rpm, 2, 2);
		intel_wakeref_auto(auto_ref, 0);
		ok &= counts(rpm, 1, 1);
	}
	intel_wakeref_auto(auto_ref, 2);
	intel_runtime_pm_put(rpm, active);
	for (i = 0; i < hz && !counts(rpm, 0, 0); i++)
		tsleep(rpm, 0, "rpmtest", 1);
	ok &= counts(rpm, 0, 0);
	intel_runtime_pm_disable(rpm);
	intel_runtime_pm_driver_last_release(rpm);
	intel_runtime_pm_fini(rpm);
	if (!ok)
		return EINVAL;
	kprintf("I915PM PASS raw and nested references, 64 extensions and cancellations, expiry\n");
	return 0;
}
