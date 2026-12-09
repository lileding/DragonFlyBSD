/* Guest-only test driver for QEMU's educational PCI device (specs/edu). */
#include <linux/pci.h>
#include <linux/firmware.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <drm/drm.h>
#include <drm/drm_device.h>
#include <drm/drm_drv.h>
#include <drm/drm_ioctl.h>
#include <sys/module.h>

int probe_i915_mmio(struct pci_dev *);

#define EDU_ID		0x00
#define EDU_LIVE	0x04
#define EDU_STATUS	0x24
#define EDU_RAISE	0x60
#define EDU_ACK		0x64
#define EDU_SRC		0x80
#define EDU_DST		0x88
#define EDU_COUNT	0x90
#define EDU_CMD		0x98
#define EDU_BUFFER	0x40000
#define EDU_START	1
#define EDU_READBACK	2
#define EDU_IRQ		4
#define EDU_DMA_DONE	0x100

/* Keep the softc alive on failure until the disposable guest shuts down. */
#define CHECK(expr) do {						\
	if (!(expr)) {							\
		kprintf("PCI FAIL %d %s\n", __LINE__, #expr);		\
		return 0;						\
	}								\
} while (0)

struct edu_softc {
	struct drm_device drm;
	u8 __iomem *regs;
	atomic_t status;
	atomic_t completed;
};

static irqreturn_t
edu_intr(int irq, void *arg)
{
	struct edu_softc *sc = container_of(arg, struct edu_softc, drm);
	u32 status = readl(sc->regs + EDU_STATUS);

	if (!status)
		return IRQ_NONE;
	writel(status, sc->regs + EDU_ACK);
	atomic_set(&sc->status, status);
	/* Make completion distinguishable from delivery on SMP. */
	if (status == 1 || status == 8)
		DELAY(1000);
	atomic_set(&sc->completed, status);
	return IRQ_HANDLED;
}

static bool
edu_wait(struct edu_softc *sc, int expected)
{
	int i;

	for (i = 0; i < 3 * hz; i++) {
		if (atomic_read(&sc->status) == expected) {
			synchronize_irq(sc->drm.pdev->irq);
			if (atomic_read(&sc->completed) != expected)
				return false;
			atomic_set(&sc->status, 0);
			return readl(sc->regs + EDU_STATUS) == 0;
		}
		tsleep(sc, 0, "eduirq", 1);
	}
	return false;
}

static bool
edu_dma(struct edu_softc *sc, dma_addr_t addr, bool readback)
{
	writeq(readback ? EDU_BUFFER : addr, sc->regs + EDU_SRC);
	writeq(readback ? addr : EDU_BUFFER, sc->regs + EDU_DST);
	writeq(PAGE_SIZE, sc->regs + EDU_COUNT);
	writel(EDU_START | EDU_IRQ | (readback ? EDU_READBACK : 0),
	    sc->regs + EDU_CMD);
	return edu_wait(sc, EDU_DMA_DONE) && !(readl(sc->regs + EDU_CMD) & EDU_START);
}

static int
edu_probe(device_t dev)
{
	if (pci_get_vendor(dev) != 0x1234 || pci_get_device(dev) != 0x11e8)
		return ENXIO;
	device_set_desc(dev, "DRM regression EDU");
	return BUS_PROBE_DEFAULT;
}

static int
edu_attach(device_t dev)
{
	struct edu_softc *sc = device_get_softc(dev);
	static const char image[] = "drm-test/test.bin";
	static const char registered[] = "drm-test/registered.bin";
	static const u8 bytes[] = "DRM\0firmware\377";
	const struct firmware *fw, *second;
	struct pci_dev *pdev;
	struct drm_pciinfo info;
	unsigned int flags;
	dma_addr_t addr;
	u8 *buf;
	int i;

	drm_init_pdev(dev, &sc->drm.pdev);
	pdev = sc->drm.pdev;
	sc->drm.dev = &pdev->dev;
	CHECK(drm_ioctl_flags(DRM_IOCTL_NR(DRM_IOCTL_GET_PCIINFO), &flags));
	CHECK(flags & DRM_RENDER_ALLOW);
	CHECK(drm_getpciinfo(&sc->drm, &info, NULL) == 0);
	CHECK(info.vendor_id == 0x1234 && info.device_id == 0x11e8);
	CHECK(info.domain == pci_get_domain(dev) && info.bus == pci_get_bus(dev));
	CHECK(info.dev == pci_get_slot(dev) && info.func == pci_get_function(dev));
	CHECK(info.revision_id == pci_get_revid(dev));
	kprintf("PCIINFO PASS render node permission and PCI identity\n");
	CHECK(request_firmware(&fw, image, &pdev->dev) == 0);
	CHECK(fw->datasize == sizeof(bytes) - 1);
	CHECK(memcmp(fw->data, bytes, fw->datasize) == 0);
	CHECK(request_firmware_direct(&second, image, &pdev->dev) == 0);
	CHECK(fw == second);
	release_firmware(fw);
	CHECK(memcmp(second->data, bytes, sizeof(bytes) - 1) == 0);
	release_firmware(second);
	CHECK(firmware_register(registered, bytes, sizeof(bytes) - 1, 1, NULL));
	CHECK(firmware_request_nowarn(&fw, registered, &pdev->dev) == 0);
	CHECK(firmware_unregister(registered) == EBUSY);
	release_firmware(fw);
	CHECK(firmware_unregister(registered) == 0);
	CHECK(request_firmware(&fw, "drm-test/missing.bin", &pdev->dev) == -ENOENT);
	CHECK(fw == NULL);
	release_firmware(fw);
	kprintf("FIRMWARE PASS file data, shared references and missing image\n");

	CHECK(pci_set_power_state(pdev, PCI_D0) == 0);
	CHECK(pci_set_power_state(pdev, PCI_D3hot) == -EOPNOTSUPP);
	CHECK(pci_set_power_state(pdev, PCI_D3cold + 1) == -EINVAL);
	CHECK(pci_get_powerstate(dev) == PCI_POWERSTATE_D0);
	kprintf("POWER PASS D0 and unsupported PCI power transitions\n");
	CHECK(pci_enable_device(pdev) == 0);
	pci_set_master(pdev);
	CHECK(pci_resource_start(pdev, 0) != 0);
	CHECK(pci_resource_len(pdev, 0) == 1024 * 1024);
	CHECK(pci_resource_flags(pdev, 0) == IORESOURCE_MEM);
	CHECK(pci_resource_len(pdev, 1) == 0);
	CHECK(pci_resource_flags(pdev, 1) == 0);
	CHECK(pci_iomap(pdev, 1, 0) == NULL);
	CHECK(pci_iomap(pdev, DEVICE_COUNT_RESOURCE, 0) == NULL);
	CHECK(probe_i915_mmio(pdev) == 0);
	sc->regs = pci_iomap(pdev, 0, 8);
	CHECK(sc->regs != NULL && (readl(sc->regs + EDU_ID) & 0xffff) == 0xed);
	writel(0x12345678, sc->regs + EDU_LIVE);
	CHECK(readl(sc->regs + EDU_LIVE) == ~0x12345678U);
	pci_iounmap(pdev, sc->regs);
	CHECK(pci_iomap_range(pdev, 0, pci_resource_len(pdev, 0), 4) == NULL);
	CHECK(pci_iomap_range(pdev, 0, ~0UL, 4) == NULL);
	sc->regs = pci_iomap_range(pdev, 0, EDU_LIVE, sizeof(u32));
	CHECK(sc->regs && readl(sc->regs) == ~0x12345678U);
	iounmap(sc->regs);
	sc->regs = pci_iomap(pdev, 0, 0);
	CHECK(sc->regs != NULL && readl(sc->regs + EDU_LIVE) == ~0x12345678U);
	kprintf("BAR PASS 1 MiB, short, offset and full MMIO mappings with bounds checks\n");

	CHECK(pdev->_irqr && !pdev->msi_enabled);
	CHECK(request_irq(pdev->irq, edu_intr, IRQF_SHARED, "edu", &sc->drm) == 0);
	CHECK(request_irq(pdev->irq, edu_intr, IRQF_SHARED, "edu", &sc->drm) == -EBUSY);
	CHECK(pci_enable_msi(pdev) == -EBUSY);
	writel(1, sc->regs + EDU_RAISE);
	CHECK(edu_wait(sc, 1));
	disable_irq(pdev->irq);
	disable_irq(pdev->irq);
	enable_irq(pdev->irq);
	CHECK(pci_read_config(dev, PCIR_COMMAND, 2) & PCIM_CMD_INTxDIS);
	enable_irq(pdev->irq);
	writel(2, sc->regs + EDU_RAISE);
	CHECK(edu_wait(sc, 2));
	free_irq(pdev->irq, &sc->drm);
	CHECK(request_irq(pdev->irq, edu_intr, IRQF_SHARED, "edu", &sc->drm) == 0);
	writel(4, sc->regs + EDU_RAISE);
	CHECK(edu_wait(sc, 4));
	free_irq(pdev->irq, &sc->drm);
	kprintf("INTX PASS synchronize, nested disable and handler re-registration\n");

	CHECK(pci_enable_msi(pdev) == 0 && pdev->msi_enabled);
	CHECK(request_irq(pdev->irq, edu_intr, 0, "edu", &sc->drm) == 0);
	writel(8, sc->regs + EDU_RAISE);
	CHECK(edu_wait(sc, 8));
	disable_irq(pdev->irq);
	enable_irq(pdev->irq);
	writel(16, sc->regs + EDU_RAISE);
	CHECK(edu_wait(sc, 16));
	free_irq(pdev->irq, &sc->drm);
	CHECK(request_irq(pdev->irq, edu_intr, 0, "edu", &sc->drm) == 0);
	writel(32, sc->regs + EDU_RAISE);
	CHECK(edu_wait(sc, 32));
	kprintf("MSI PASS synchronize, delivery, resume and handler re-registration\n");

	buf = dma_alloc_coherent(&pdev->dev, PAGE_SIZE, &addr, GFP_KERNEL);
	CHECK(buf && addr <= DMA_BIT_MASK(32) - (PAGE_SIZE - 1));
	for (i = 0; i < PAGE_SIZE; i++)
		buf[i] = (u8)(i ^ (i >> 8));
	CHECK(edu_dma(sc, addr, false));
	memset(buf, 0, PAGE_SIZE);
	CHECK(edu_dma(sc, addr, true));
	for (i = 0; i < PAGE_SIZE; i++)
		CHECK(buf[i] == (u8)(i ^ (i >> 8)));
	dma_free_coherent(&pdev->dev, PAGE_SIZE, buf, addr);
	pci_clear_master(pdev);
	kprintf("DMA PASS coherent page round trip with MSI completion\n");

	disable_irq(pdev->irq);
	free_irq(pdev->irq, &sc->drm);
	CHECK(pdev->msi_enabled && pdev->_irqr);
	pci_disable_msi(pdev);
	CHECK(!pdev->msi_enabled && !pdev->_irqr && !pdev->irq && !pdev->_irq_entry);
	pci_iounmap(pdev, sc->regs);
	drm_fini_pdev(&sc->drm.pdev);
	CHECK(sc->drm.pdev == NULL);
	kprintf("PCI PASS resource cleanup\n");
	return 0;
}

static device_method_t edu_methods[] = {
	DEVMETHOD(device_probe, edu_probe),
	DEVMETHOD(device_attach, edu_attach),
	DEVMETHOD_END
};
static driver_t edu_driver = { "drmedu", edu_methods, sizeof(struct edu_softc) };
static devclass_t edu_devclass;
DRIVER_MODULE(drmedu, pci, edu_driver, edu_devclass, NULL, NULL);
