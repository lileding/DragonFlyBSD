/* SPDX-License-Identifier: MIT */
/* Run i915's actual GT register mapping path against the QEMU EDU BAR. */
#include "i915_drv.h"
#include "../drm_internal.h"

int probe_i915_mmio(struct pci_dev *);

int
probe_i915_mmio(struct pci_dev *pdev)
{
	static const struct intel_device_info info;
	static struct drm_i915_private i915;
	struct intel_uncore *uncore = &i915.uncore;
	phys_addr_t base = pci_resource_start(pdev, 0);
	int error = EINVAL;

	i915.__info = &info;
	i915.drm.pdev = pdev;
	i915.drm.dev = &pdev->dev;
	uncore->i915 = &i915;
	INIT_LIST_HEAD(&i915.drm.managed.resources);
	lockinit(&i915.drm.managed.lock, "i915mmio", 0, 0);

	/* EDU has 1 MiB. A Gen12 window needs 2 MiB, a Gen4 one 512 KiB. */
	i915.__runtime.graphics.ip.ver = 12;
	if (intel_uncore_setup_mmio(uncore, base) != -ENODEV ||
	    !list_empty(&i915.drm.managed.resources))
		goto out;
	i915.__runtime.graphics.ip.ver = 4;
	if (intel_uncore_setup_mmio(uncore, base + 768 * 1024) != -ENODEV ||
	    intel_uncore_setup_mmio(uncore, base) || !uncore->regs ||
	    list_empty(&i915.drm.managed.resources))
		goto out;
	if ((readl(uncore->regs) & 0xffff) != 0xed)
		goto out;
	error = 0;
out:
	drm_managed_release(&i915.drm);
	lockuninit(&i915.drm.managed.lock);
	if (!error)
		kprintf("I915MMIO PASS GT register mapping, BAR bounds and managed release\n");
	return error;
}
