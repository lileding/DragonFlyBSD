/*
 * Copyright (c) 2015 Imre Vadász <imre@vdsz.com>
 * Copyright (c) 2015 Rimvydas Jasinskas
 * Copyright (c) 2018 François Tigeot <ftigeot@wolfpond.org>
 *
 * DRM Dragonfly-specific helper functions
 *
 * Permission to use, copy, modify, distribute, and sell this software and its
 * documentation for any purpose is hereby granted without fee, provided that
 * the above copyright notice appear in all copies and that both that copyright
 * notice and this permission notice appear in supporting documentation, and
 * that the name of the copyright holders not be used in advertising or
 * publicity pertaining to distribution of the software without specific,
 * written prior permission.  The copyright holders make no representations
 * about the suitability of this software for any purpose.  It is provided "as
 * is" without express or implied warranty.
 *
 * THE COPYRIGHT HOLDERS DISCLAIM ALL WARRANTIES WITH REGARD TO THIS SOFTWARE,
 * INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS, IN NO
 * EVENT SHALL THE COPYRIGHT HOLDERS BE LIABLE FOR ANY SPECIAL, INDIRECT OR
 * CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE,
 * DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER
 * TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE
 * OF THIS SOFTWARE.
 */

#include <sys/libkern.h>
#include <sys/ctype.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <linux/fb.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/string.h>

/*
 * An implementation of fb_get_options()
 * This can be used to set the video mode used for the syscons fb console,
 * a la "video=..." in linux.
 */
int
fb_get_options(const char *connector_name, char **option)
{
	char buf[128], str[1024];

	/*
	 * Where on linux one would use the command line option
	 * video=LVDS-1:<video-mode>, the corresponding tunable is
	 * drm.video.LVDS-1=<video-mode>.
	 * e.g. drm.video.LVDS-1=1024x768 sets the LVDS-1 connector to
	 * a 1024x768 video mode in the syscons framebuffer console.
	 * See https://wiki.archlinux.org/index.php/Kernel_mode_setting
	 * for an explanation of the video mode command line option.
	 */
	memset(str, 0, sizeof(str));
	ksnprintf(buf, sizeof(buf), "drm.video.%s", connector_name);
	if (kgetenv_string(buf, str, sizeof(str)-1)) {
		kprintf("found kenv %s=%s\n", buf, str);
		*option = kstrdup(str, M_DRM);
		return (0);
	} else {
		kprintf("tunable %s is not set\n", buf);
		return (1);
	}
}

/*
 * Similar to kvsprintf() but call kmalloc(M_DRM) to auto allocate a string
 * buffer that's large enough.
 */
char *kvasprintf(int flags, const char *format, va_list ap)
{
	char *str;
	size_t size;
	va_list aq;

	va_copy(aq, ap);
	size = kvsnprintf(NULL, 0, format, aq);
	va_end(aq);

	str = kmalloc(size+1, M_DRM, flags);
	if (str == NULL)
		return NULL;

	kvsnprintf(str, size+1, format, ap);

	return str;
}

/* mimic ksnprintf(), return pointer to char* and match drm api */
char *kasprintf(int flags, const char *format, ...)
{
	char *str;
	va_list ap;

	va_start(ap, format);
	str = kvasprintf(flags, format, ap);
	va_end(ap);

	return str;
}

/*
 * XXX pci glue logic helpers
 * Should be done in drm_pci_init(), pending drm update.
 * Assumes static runtime data.
 * Only for usage in *_driver_[un]load()
 */

static void drm_fill_pdev(device_t dev, struct pci_dev *pdev)
{
	pdev->dev.bsddev = dev;
	pdev->devfn = PCI_DEVFN(pci_get_slot(dev), pci_get_function(dev));
	pdev->vendor = pci_get_vendor(dev);
	pdev->device = pci_get_device(dev);
	pdev->subsystem_vendor = pci_get_subvendor(dev);
	pdev->subsystem_device = pci_get_subdevice(dev);

	pdev->revision = pci_get_revid(dev) & 0xff;
}

static void
drm_alloc_pdev_irq(device_t dev, struct pci_dev *pdev, int msi_enable)
{
	u_int irq_flags;

	pdev->_irq_type = pci_alloc_1intr(dev, msi_enable,
	    &pdev->_irqrid, &irq_flags);

	pdev->_irqr = bus_alloc_resource_any(dev, SYS_RES_IRQ,
	    &pdev->_irqrid, irq_flags);
	if (!pdev->_irqr)
		return;

	pdev->irq = (int)rman_get_start(pdev->_irqr);
	pdev->msi_enabled = (pdev->_irq_type == PCI_INTR_TYPE_MSI);
}

void drm_init_pdev(device_t dev, struct pci_dev **pdev)
{
	BUG_ON(*pdev != NULL);

	*pdev = kzalloc(sizeof(struct pci_dev), GFP_KERNEL);
	drm_fill_pdev(dev, *pdev);

	/*
	 * Start on the legacy interrupt.  A driver which wants MSI calls
	 * pci_enable_msi() once it knows the device.  The per-device
	 * msi.enable tunable still overrides the initial choice.
	 */
	drm_alloc_pdev_irq(dev, *pdev, 0);

	(*pdev)->bus = kzalloc(sizeof(struct pci_bus), GFP_KERNEL);
	(*pdev)->bus->self = kzalloc(sizeof(struct pci_dev), GFP_KERNEL);

	/* The bridge does not use an interrupt itself. */
	drm_fill_pdev(device_get_parent(dev), (*pdev)->bus->self);
	(*pdev)->bus->number = pci_get_bus(dev);
}

static void
drm_release_pdev_irq(struct pci_dev *pdev)
{
	if (pdev->_irqr != NULL) {
		drm_teardown_irq(pdev);
		bus_release_resource(pdev->dev.bsddev, SYS_RES_IRQ,
		    pdev->_irqrid, pdev->_irqr);
		pdev->_irqr = NULL;
	}
	if (pdev->_irq_type == PCI_INTR_TYPE_MSI)
		pci_release_msi(pdev->dev.bsddev);
	pdev->_irq_type = 0;
	pdev->irq = 0;
	pdev->msi_enabled = 0;
}

/*
 * Linux-style MSI enablement.  Only the allocation happens here; whether
 * MSI should be used is decided by the driver.  Must be called before
 * request_irq(), because the legacy resource is released and replaced.
 */
int
pci_enable_msi(struct pci_dev *pdev)
{
	device_t dev;
	struct resource *irqr;
	u_int irq_flags;
	int irq_type, irqrid;

	if (pdev->_irq_type == PCI_INTR_TYPE_MSI && pdev->_irqr != NULL)
		return 0;
	if (pdev->_irq_handler)
		return -EBUSY;

	dev = pdev->dev.bsddev;

	/*
	 * pci_alloc_msi() refuses to allocate while the legacy interrupt
	 * is still held, so release it first and put it back on failure.
	 */
	drm_release_pdev_irq(pdev);

	irq_type = pci_alloc_1intr(dev, 1, &irqrid, &irq_flags);
	if (irq_type != PCI_INTR_TYPE_MSI) {
		drm_alloc_pdev_irq(dev, pdev, 0);
		return -ENODEV;
	}

	irqr = bus_alloc_resource_any(dev, SYS_RES_IRQ, &irqrid, irq_flags);
	if (irqr == NULL) {
		pci_release_msi(dev);
		drm_alloc_pdev_irq(dev, pdev, 0);
		return -ENOMEM;
	}

	pdev->_irq_type = irq_type;
	pdev->_irqrid = irqrid;
	pdev->_irqr = irqr;
	pdev->irq = (int)rman_get_start(irqr);
	pdev->msi_enabled = 1;

	return 0;
}

/*
 * Drop the MSI vector and leave the device without an interrupt
 * resource.  All callers are on error or teardown paths; the device must
 * not have an interrupt handler installed.
 */
void
pci_disable_msi(struct pci_dev *pdev)
{
	if (pdev->_irq_handler)
		return;

	if (pdev->_irq_type == PCI_INTR_TYPE_MSI)
		drm_release_pdev_irq(pdev);
}

void drm_fini_pdev(struct pci_dev **pdev)
{
	if (*pdev == NULL)
		return;

	drm_release_pdev_irq((*pdev)->bus->self);
	kfree((*pdev)->bus->self);
	kfree((*pdev)->bus);

	drm_release_pdev_irq(*pdev);
	kfree(*pdev);
	*pdev = NULL;
}
