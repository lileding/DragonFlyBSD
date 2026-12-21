/*
 * Copyright (c) 2020 François Tigeot <ftigeot@wolfpond.org>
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

#include <linux/pci.h>
#include <linux/delay.h>

static int
pcie_capability_offset(struct pci_dev *dev, int pos, int width)
{
	int base;

	if (dev == NULL || dev->dev.bsddev == NULL || (pos & (width - 1)) ||
	    !pcie_capability_reg_implemented(dev, pos))
		return -EINVAL;
	base = pci_pcie_cap(dev);
	return base ? base + pos : -EINVAL;
}

int
pcie_capability_read_word(struct pci_dev *dev, int pos, u16 *dst)
{
	int where = pcie_capability_offset(dev, pos, sizeof(*dst));

	*dst = 0;
	if (where < 0)
		return where;
	return pci_read_config_word(dev, where, dst);
}

int
pcie_capability_clear_and_set_word(struct pci_dev *dev, int pos,
    u16 clear, u16 set)
{
	u16 value;
	int where = pcie_capability_offset(dev, pos, sizeof(value));

	if (where < 0)
		return where;
	if (pci_read_config_word(dev, where, &value) || value == 0xffff)
		return -EIO;
	return pci_write_config_word(dev, where, (value & ~clear) | set);
}

int
pcie_capability_read_dword(struct pci_dev *dev, int pos, u32 *dst)
{
	int where = pcie_capability_offset(dev, pos, sizeof(*dst));

	*dst = 0;
	if (where < 0)
		return where;
	return pci_read_config_dword(dev, where, dst);
}

/* Return the validated offset so a read-modify-write uses the same word. */
static int
pcie_read_devctl(struct pci_dev *dev, u16 *ctl)
{
	int where = pcie_capability_offset(dev, PCI_EXP_DEVCTL, sizeof(*ctl));

	if (where < 0)
		return where;
	if (pci_read_config_word(dev, where, ctl) || *ctl == 0xffff)
		return -EIO;
	return where;
}

int
pcie_get_readrq(struct pci_dev *dev)
{
	u16 ctl;
	int where = pcie_read_devctl(dev, &ctl);

	if (where < 0)
		return where;
	return 128 << ((ctl & PCIEM_DEVCTL_MAX_READRQ_MASK) >> 12);
}

int
pcie_set_readrq(struct pci_dev *dev, int rq)
{
	u16 ctl;
	int where;

	if (rq < 128 || rq > 4096 || !is_power_of_2(rq))
		return -EINVAL;
	where = pcie_read_devctl(dev, &ctl);
	if (where < 0)
		return where;
	ctl &= ~PCIEM_DEVCTL_MAX_READRQ_MASK;
	ctl |= (ffs(rq) - 8) << 12;
	return pci_write_config_word(dev, where, ctl);
}

/* Link Capabilities and Link Status use the same speed codes. */
static const struct {
	enum pci_bus_speed speed;
	u32 mbps;	/* Per lane, after 8b/10b or 128b/130b encoding. */
} pcie_rates[] = {
	[0] = { PCI_SPEED_UNKNOWN, 0 },
	[1] = { PCIE_SPEED_2_5GT, 2500 * 8 / 10 },
	[2] = { PCIE_SPEED_5_0GT, 5000 * 8 / 10 },
	[3] = { PCIE_SPEED_8_0GT, 8000 * 128 / 130 },
	[4] = { PCIE_SPEED_16_0GT, 16000 * 128 / 130 },
	[5] = { PCIE_SPEED_32_0GT, 32000 * 128 / 130 },
};

static enum pcie_link_width
pcie_width(unsigned int lanes)
{
	switch (lanes) {
	case PCIE_LNK_X1:
	case PCIE_LNK_X2:
	case PCIE_LNK_X4:
	case PCIE_LNK_X8:
	case PCIE_LNK_X12:
	case PCIE_LNK_X16:
	case PCIE_LNK_X32:
		return lanes;
	default:
		return PCIE_LNK_WIDTH_UNKNOWN;
	}
}

enum pci_bus_speed
pcie_get_speed_cap(struct pci_dev *dev)
{
	u32 cap, code;

	/* Link Capabilities 2 has a bit per supported speed. */
	if (!pcie_capability_read_dword(dev, PCI_EXP_LNKCAP2, &cap) &&
	    !PCI_POSSIBLE_ERROR(cap)) {
		cap &= GENMASK(nitems(pcie_rates) - 1, 1);
		if (cap)
			return pcie_rates[fls(cap) - 1].speed;
	}
	if (pcie_capability_read_dword(dev, PCI_EXP_LNKCAP, &cap))
		return PCI_SPEED_UNKNOWN;
	code = cap & PCI_EXP_LNKCAP_SLS;
	if (code >= nitems(pcie_rates))
		return PCI_SPEED_UNKNOWN;
	return pcie_rates[code].speed;
}

enum pcie_link_width
pcie_get_width_cap(struct pci_dev *dev)
{
	u32 cap;

	if (pcie_capability_read_dword(dev, PCI_EXP_LNKCAP, &cap))
		return PCIE_LNK_WIDTH_UNKNOWN;
	return pcie_width((cap & PCI_EXP_LNKCAP_MLW) >> 4);
}

/*
 * Report a single limiting link, not independently minimized speed and
 * width.  A missing or invalid hop cannot establish the path bandwidth.
 */
u32
pcie_bandwidth_available(struct pci_dev *dev, struct pci_dev **limiting_dev,
    enum pci_bus_speed *speed, enum pcie_link_width *width)
{
	struct pci_dev *limit = NULL;
	enum pcie_link_width lanes, min_width = PCIE_LNK_WIDTH_UNKNOWN;
	enum pci_bus_speed min_speed = PCI_SPEED_UNKNOWN;
	u32 code, bw, min_bw = 0;
	u16 status;

	if (limiting_dev)
		*limiting_dev = NULL;
	if (speed)
		*speed = PCI_SPEED_UNKNOWN;
	if (width)
		*width = PCIE_LNK_WIDTH_UNKNOWN;

	for (; dev != NULL; dev = pci_upstream_bridge(dev)) {
		if (pcie_capability_read_word(dev, PCI_EXP_LNKSTA, &status))
			return 0;
		code = status & PCI_EXP_LNKSTA_CLS;
		lanes = pcie_width((status & PCI_EXP_LNKSTA_NLW) >> 4);
		if (code == 0 || code >= nitems(pcie_rates) ||
		    lanes == PCIE_LNK_WIDTH_UNKNOWN)
			return 0;
		bw = lanes * pcie_rates[code].mbps;
		if (limit == NULL || bw <= min_bw) {
			limit = dev;
			min_bw = bw;
			min_speed = pcie_rates[code].speed;
			min_width = lanes;
		}
	}
	if (limiting_dev)
		*limiting_dev = limit;
	if (speed)
		*speed = min_speed;
	if (width)
		*width = min_width;
	return min_bw;
}

bool
pcie_aspm_enabled(struct pci_dev *dev)
{
	struct pci_dev *parent = pci_upstream_bridge(dev);
	u16 up, down;

	if (parent == NULL ||
	    pcie_capability_read_word(dev, PCI_EXP_LNKCTL, &down) ||
	    pcie_capability_read_word(parent, PCI_EXP_LNKCTL, &up) ||
	    up == 0xffff || down == 0xffff)
		return false;
	/* L0s is directional. L1 requires both ends of the link. */
	return ((up | down) & PCIEM_LNKCTL_ASPM_L0S) ||
	    ((up & down) & PCIEM_LNKCTL_ASPM_L1);
}

int
pci_wait_for_pending_transaction(struct pci_dev *dev)
{
	u16 status;
	int i;

	if (!pci_is_pcie(dev->dev.bsddev))
		return 1;
	for (i = 0; i < 4; i++) {
		if (i)
			msleep(100 << (i - 1));
		if (pcie_capability_read_word(dev, PCI_EXP_DEVSTA, &status) ||
		    status == 0xffff)
			return 0;
		if (!(status & PCI_EXP_DEVSTA_TRPND))
			return 1;
	}
	return 0;
}
