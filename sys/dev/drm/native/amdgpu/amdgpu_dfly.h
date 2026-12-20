/* DragonFly build environment for the imported amdgpu sources. */
#ifndef _AMDGPU_DFLY_H_
#define _AMDGPU_DFLY_H_

#include "../../kconfig.h"
#include <linux/timer.h>
#include <linux/delay.h>
#include <sys/bus_dma.h>
#include <linux/build_bug.h>
#include <linux/module.h>
#include <linux/stat.h>
#include <linux/sizes.h>
#include <linux/pci.h>
#include <drm/drm_obs_pci.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/rwsem.h>
#include <linux/dma-fence.h>
#include <linux/i2c.h>
#include <linux/err.h>
#include <vm/vm_page2.h>
#include <linux/string_choices.h>
#include <sys/pool.h>
#include <linux/ktime.h>
#include <linux/overflow.h>
#include <linux/workqueue.h>
#include <linux/backlight.h>
#include <sys/reboot.h>
#include <machine/cpufunc.h>
#include <machine/inttypes.h>

/* OpenBSD's singly linked tail queues use DragonFly STAILQ operations. */
#define SIMPLEQ_HEAD	STAILQ_HEAD
#define SIMPLEQ_ENTRY	STAILQ_ENTRY
#define SIMPLEQ_INIT	STAILQ_INIT

/*
 * VCN uses task_set(&work->task, fn, work) to replace the idle callback.
 * Our work_struct has no embedded task. Keep the initialized delayed work
 * and restore the handler's original work_struct signature.
 */
static inline void
amdgpu_set_work_func(struct work_struct *work, void (*fn)(void *))
{
	work->func = (void (*)(struct work_struct *))fn;
}
#define task_set(task, fn, arg) amdgpu_set_work_func((arg), (fn))

#define OPTIMIZER_HIDE_VAR(x) __asm__ volatile("" : "+r" (x))

struct cdev_pager_ops;
extern const struct cdev_pager_ops amdgpu_gem_vm_ops;

#define TUNABLE_hexint TUNABLE_uint
#define TUNABLE_bint TUNABLE_int
#define TUNABLE_ullong(name, var) TUNABLE_ULONG(_TUNABLE_VAR(.name), (u_long *)&(var))
#define PCI_CLASS_DISPLAY_VGA ((PCIC_DISPLAY << 8) | PCIS_DISPLAY_VGA)
#define PCI_CLASS_DISPLAY_OTHER ((PCIC_DISPLAY << 8) | PCIS_DISPLAY_OTHER)
#define PCI_CLASS_ACCELERATOR_PROCESSING 0x1200
#define X86_HYPER_MS_HYPERV 2
#define PCI_VENDOR_ID_AMD 0x1022
#define PCI_EXP_TYPE_UPSTREAM 5
#define ZERO_OR_NULL_PTR(p) ((uintptr_t)(p) <= (uintptr_t)ZERO_SIZE_PTR)
#define in_interrupt() (mycpu->gd_intr_nesting_level != 0)
#define num_possible_nodes() 1
#define ktime_divns(t, d) ((t) / (d))
#define usleep_range_state(lo, hi, state) usleep_range(lo, hi)
#define pr_info_ratelimited(fmt, ...) do { \
	static struct timeval last; static int count; \
	if (ppsratecheck(&last, &count, 10)) pr_info(fmt, ##__VA_ARGS__); \
} while (0)
#define orderly_poweroff(force) shutdown_nice(RB_POWEROFF)

struct dentry;

static inline void
bitmap_to_arr32(u32 *dst, const unsigned long *src, unsigned int bits)
{
	unsigned int words = howmany(bits, 32);

	memcpy(dst, src, words * sizeof(*dst));
	if (bits % 32)
		dst[words - 1] &= (1U << (bits % 32)) - 1;
}

static inline char *
strnstr(const char *s, const char *needle, size_t len)
{
	size_t n = strlen(needle);

	if (n == 0)
		return (char *)s;
	while (len >= n && *s) {
		if (strncmp(s, needle, n) == 0)
			return (char *)s;
		++s;
		--len;
	}
	return NULL;
}

#define HW_ERR "Hardware Error: "
#ifndef FW_BUG
#define FW_BUG "[Firmware Bug]: "
#endif
static inline u16
pci_dev_id(struct pci_dev *pdev)
{
	return (((pdev->bus != NULL ? pdev->bus->number : 0) & 0xff) << 8) |
	    (pdev->devfn & 0xff);
}
#define EHWPOISON EIO

#define num_online_nodes() 1
#define dev_emerg dev_err
#define dev_WARN_ONCE(dev, cond, ...) WARN_ONCE(cond, __VA_ARGS__)
#define pr_warn_once(fmt, ...) WARN_ONCE(1, fmt, ##__VA_ARGS__)
#define dev_dbg_once(dev, fmt, ...) do {				\
	static int printed;						\
	if (atomic_cmpset_int(&printed, 0, 1))				\
		dev_dbg(dev, fmt, ##__VA_ARGS__);			\
} while (0)
#define str_read_write(write) ((write) ? "write" : "read")

#define devm_i2c_add_adapter(dev, adap) i2c_add_adapter(adap)
#define list_is_head(p, h) ((p) == (h))
#define min_not_zero(a, b) ({ __auto_type _a = (a); __auto_type _b = (b); \
	_a == 0 ? _b : (_b == 0 ? _a : min(_a, _b)); })

DEFINE_FREE(kfree, void *, if (_T) kfree(_T))
LINUX_DEFINE_CLASS(rwsem_read, struct lock *, up_read(_T),
    (down_read(l), l), struct lock *l)

#define SZ_4 4
#define pfn_to_nid(pfn) 0
#define dma_buf_is_dynamic(buf) false
#define PCI_PRIMARY_BUS 0x18
#define PCI_ERS_RESULT_RECOVERED 1
#define pci_is_thunderbolt_attached(pdev) false
#define dev_is_removable(dev) false
#define apple_gmux_detect(a, b) false
#define component_add(dev, ops) component_add_typed(dev, ops, 0)
#define pci_dev_is_disconnected(pdev) (!pci_device_is_present(pdev))
#define dev_dbg_ratelimited(dev, fmt, ...) do {			\
	static struct timeval last; static int count;			\
	if (ppsratecheck(&last, &count, 10)) dev_dbg(dev, fmt, ##__VA_ARGS__); \
} while (0)
#define dev_warn_ratelimited(dev, fmt, ...) do {			\
	static struct timeval last; static int count;			\
	if (ppsratecheck(&last, &count, 10)) dev_warn(dev, fmt, ##__VA_ARGS__); \
} while (0)

struct amdgpu_irq_guard {
	spinlock_t *lock;
	unsigned long flags;
};

LINUX_DEFINE_CLASS(spinlock_irqsave, struct amdgpu_irq_guard,
    spin_unlock_irqrestore(_T.lock, _T.flags),
    ({ struct amdgpu_irq_guard g = { .lock = l };
       spin_lock_irqsave(l, g.flags); g; }), spinlock_t *l)

static inline bool
pci_device_is_present(struct pci_dev *pdev)
{
	u16 vendor;

	return !pci_read_config_word(pdev, 0, &vendor) && vendor == pdev->vendor;
}

static inline bool
pci_is_root_bus(struct pci_bus *bus)
{
	return !bus || !bus->number;
}

static inline struct pci_dev *
pci_upstream_bridge(struct pci_dev *pdev)
{
	return pci_is_root_bus(pdev->bus) ? NULL : pdev->bus->self;
}

static inline bool
pcie_aspm_enabled(struct pci_dev *pdev)
{
	u16 ctl;

	return !pcie_capability_read_word(pdev, PCI_EXP_LNKCTL, &ctl) &&
	    (ctl & 3) != 0;
}

static inline void
pci_wait_for_pending_transaction(struct pci_dev *pdev)
{
	u16 status;

	for (int i = 0; i < 4; i++) {
		if (pcie_capability_read_word(pdev, PCI_EXP_DEVSTA, &status) ||
		    !(status & PCI_EXP_DEVSTA_TRPND))
			break;
		msleep(100);
	}
}

static inline u32
pcie_bandwidth_available(struct pci_dev *pdev, struct pci_dev **limiting_dev,
    enum pci_bus_speed *speed, enum pcie_link_width *width)
{
	u16 status;

	if (limiting_dev)
		*limiting_dev = NULL;
	if (pcie_capability_read_word(pdev, PCI_EXP_LNKSTA, &status))
		return 0;
	if (speed && (status & 15) >= 1 && (status & 15) <= 5)
		*speed = PCIE_SPEED_2_5GT + (status & 15) - 1;
	if (width)
		*width = (status >> 4) & 63;
	return 0;
}

/* As in OpenBSD, i2c_add_adapter does not allocate a devres entry. */
static inline void *
devres_open_group(struct device *dev, void *ident, gfp_t gfp)
{
	return ident ? ident : dev;
}

static inline void
devres_close_group(struct device *dev, void *ident)
{
}

static inline void
devres_release_group(struct device *dev, void *ident)
{
}


static inline void
vga_switcheroo_fini_domain_pm_ops(struct device *dev)
{
}


#include <drm/drm_obs_curproc.h>

#endif
