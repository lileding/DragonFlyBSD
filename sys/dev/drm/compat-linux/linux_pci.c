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

static int
pcie_capability_offset(struct pci_dev *dev, int pos, int width)
{
	int base;

	if ((pos & (width - 1)) || !pcie_capability_reg_implemented(dev, pos))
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
pcie_capability_read_dword(struct pci_dev *dev, int pos, u32 *dst)
{
	int where = pcie_capability_offset(dev, pos, sizeof(*dst));

	*dst = 0;
	if (where < 0)
		return where;
	return pci_read_config_dword(dev, where, dst);
}
