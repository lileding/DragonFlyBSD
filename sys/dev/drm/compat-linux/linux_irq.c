/*
 * Copyright (c) 2018-2019 François Tigeot <ftigeot@wolfpond.org>
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice unmodified, this list of conditions, and the following
 *    disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include <linux/device.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/rman.h>
#include <sys/serialize.h>
#include <linux/slab.h>
#include <linux/interrupt.h>
#include <drm/drm_device.h>

#include <sys/bus.h>
#include <bus/pci/pcivar.h>

struct irq_data {
	unsigned int		irq;
	void			*dev_id;
	irq_handler_t		handler;
	unsigned int		disable_depth;
	struct pci_dev		*pdev;
	void			*cookiep;
	struct			lwkt_serialize irq_lock;
	SLIST_ENTRY(irq_data)	id_irq_entries;
};

static struct lock irqdata_lock = LOCK_INITIALIZER("dlidl", 0, LK_CANRECURSE);

static SLIST_HEAD(irq_data_list_head, irq_data) irq_list = SLIST_HEAD_INITIALIZER(irq_list);

/* DragonFly irq handler, used to invoke Linux ones */
static void
linux_irq_handler(void *arg)
{
	struct irq_data *irq_entry = arg;

	irq_entry->handler(irq_entry->irq, irq_entry->dev_id);
}

/*
 * The PCI bus disables MSI on the last teardown but keeps the message
 * address cached until pci_release_msi(). Keep the bus handler registered
 * for the vector lifetime and gate the driver callback with its serializer.
 * INTx uses bus teardown to mask the level-triggered line at the device.
 */
static int
linux_setup_irq(struct irq_data *entry)
{
	struct pci_dev *pdev = entry->pdev;
	void *cookie;
	int error;

	if (entry->cookiep != NULL) {
		lwkt_serialize_handler_enable(&entry->irq_lock);
		return 0;
	}
	error = bus_setup_intr(pdev->dev.bsddev, pdev->_irqr, INTR_MPSAFE,
	    linux_irq_handler, entry, &cookie, &entry->irq_lock);
	if (error == 0)
		entry->cookiep = cookie;
	return error;
}

static void
linux_stop_irq(struct irq_data *entry)
{
	struct pci_dev *pdev = entry->pdev;

	if (pdev->msi_enabled) {
		lwkt_serialize_enter(&entry->irq_lock);
		lwkt_serialize_handler_disable(&entry->irq_lock);
		lwkt_serialize_exit(&entry->irq_lock);
	} else {
		bus_teardown_intr(pdev->dev.bsddev, pdev->_irqr, entry->cookiep);
		entry->cookiep = NULL;
	}
}

void
drm_teardown_irq(struct pci_dev *pdev)
{
	struct irq_data *entry;

	lockmgr(&irqdata_lock, LK_EXCLUSIVE);
	entry = pdev->_irq_entry;
	if (entry != NULL) {
		if (entry->cookiep != NULL)
			bus_teardown_intr(pdev->dev.bsddev, pdev->_irqr,
			    entry->cookiep);
		SLIST_REMOVE(&irq_list, entry, irq_data, id_irq_entries);
		pdev->_irq_entry = NULL;
		pdev->_irq_handler = 0;
		kfree(entry);
	}
	lockmgr(&irqdata_lock, LK_RELEASE);
}

int
request_irq(unsigned int irq, irq_handler_t handler,
	    unsigned long flags, const char *name, void *dev)
{
	struct drm_device *ddev = dev;
	struct pci_dev *pdev = ddev ? ddev->pdev : NULL;
	struct irq_data *entry;
	int error;

	if (pdev == NULL || pdev->_irqr == NULL || irq != pdev->irq ||
	    handler == NULL)
		return -EINVAL;

	lockmgr(&irqdata_lock, LK_EXCLUSIVE);
	if (pdev->_irq_handler) {
		lockmgr(&irqdata_lock, LK_RELEASE);
		return -EBUSY;
	}
	entry = pdev->_irq_entry;
	if (entry == NULL) {
		entry = kmalloc(sizeof(*entry), M_DRM, M_WAITOK | M_ZERO);
		entry->pdev = pdev;
		entry->irq = irq;
		lwkt_serialize_init(&entry->irq_lock);
		SLIST_INSERT_HEAD(&irq_list, entry, id_irq_entries);
		pdev->_irq_entry = entry;
	}
	entry->dev_id = dev;
	entry->handler = handler;
	entry->disable_depth = 0;
	error = linux_setup_irq(entry);
	if (error == 0)
		pdev->_irq_handler = 1;
	else {
		entry->dev_id = NULL;
		entry->handler = NULL;
	}
	lockmgr(&irqdata_lock, LK_RELEASE);
	return -error;
}

void
free_irq(unsigned int irq, void *dev_id)
{
	struct drm_device *ddev = dev_id;
	struct irq_data *entry;

	lockmgr(&irqdata_lock, LK_EXCLUSIVE);
	entry = ddev->pdev->_irq_entry;
	if (entry != NULL && entry->irq == irq && entry->dev_id == dev_id) {
		if (entry->disable_depth == 0)
			linux_stop_irq(entry);
		entry->dev_id = NULL;
		entry->handler = NULL;
		entry->pdev->_irq_handler = 0;
	}
	lockmgr(&irqdata_lock, LK_RELEASE);
}

/* Wait out active handlers without masking the line or changing its depth. */
void
synchronize_irq(unsigned int irq)
{
	struct irq_data *entry;

	lockmgr(&irqdata_lock, LK_EXCLUSIVE);
	SLIST_FOREACH(entry, &irq_list, id_irq_entries) {
		if (entry->irq != irq || entry->handler == NULL)
			continue;
		lwkt_serialize_enter(&entry->irq_lock);
		lwkt_serialize_exit(&entry->irq_lock);
	}
	lockmgr(&irqdata_lock, LK_RELEASE);
}

void
disable_irq(unsigned int irq)
{
	struct irq_data *entry;

	lockmgr(&irqdata_lock, LK_EXCLUSIVE);
	SLIST_FOREACH(entry, &irq_list, id_irq_entries) {
		if (entry->irq != irq || entry->handler == NULL)
			continue;
		if (entry->disable_depth++ == 0)
			linux_stop_irq(entry);
	}
	lockmgr(&irqdata_lock, LK_RELEASE);
}

void
enable_irq(unsigned int irq)
{
	struct irq_data *entry;
	int error;

	lockmgr(&irqdata_lock, LK_EXCLUSIVE);
	SLIST_FOREACH(entry, &irq_list, id_irq_entries) {
		if (entry->irq != irq || entry->handler == NULL ||
		    entry->disable_depth == 0)
			continue;
		if (--entry->disable_depth != 0)
			continue;
		error = linux_setup_irq(entry);
		if (error) {
			entry->disable_depth = 1;
			device_printf(entry->pdev->dev.bsddev,
			    "cannot enable irq %u: %d\n", irq, error);
		}
	}
	lockmgr(&irqdata_lock, LK_RELEASE);
}
