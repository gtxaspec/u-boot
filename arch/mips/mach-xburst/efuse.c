// SPDX-License-Identifier: GPL-2.0+
/*
 * Ingenic XBurst per-die eFUSE chip serial. The 128-bit serial sits at a fixed
 * address that is the same across the T-series; both the Ethernet MAC
 * derivation (ethaddr.c) and the DFU gadget's USB serial number (dfu.c) read
 * it, so the access lives here once.
 */

#include <wait_bit.h>
#include <asm/io.h>
#include <mach/efuse.h>
#include <linux/bitops.h>
#include <linux/kconfig.h>
#include <linux/types.h>

/* eFUSE chip-serial words, uncached KSEG1 (physical 0x13540200..). */
#define XBURST_EFUSE_SERIAL0	0xb3540200
#define XBURST_EFUSE_SERIAL1	0xb3540204
#define XBURST_EFUSE_SERIAL2	0xb3540208
#define XBURST_EFUSE_SERIAL3	0xb354023c

void xburst_chip_serial(u32 s[4])
{
	s[0] = readl((void __iomem *)XBURST_EFUSE_SERIAL0);
	s[1] = readl((void __iomem *)XBURST_EFUSE_SERIAL1);
	s[2] = readl((void __iomem *)XBURST_EFUSE_SERIAL2);
	s[3] = readl((void __iomem *)XBURST_EFUSE_SERIAL3);
}

/* eFUSE controller, uncached KSEG1 (physical 0x13540000). */
#define XBURST_EFUSE_CTRL	0xb3540000
#define   EFUSE_CTRL_ADDR(n)	((n) << 21)
#define   EFUSE_CTRL_RD_EN	BIT(0)
#define XBURST_EFUSE_CFG	0xb3540004
#define   EFUSE_CFG_RD_ADJ_MAX	(0xf << 20)
#define XBURST_EFUSE_STATE	0xb3540008
#define   EFUSE_STATE_RD_DONE	BIT(0)
#define XBURST_EFUSE_DATA	0xb354000c

/* CPM register gating the T10's eFUSE controller. */
#define XBURST_CPM_EFUSE_GATE	0xb00000b8
#define   EFUSE_GATE		BIT(1)

#define XBURST_CHIP_ID_LEN	12

/* Read the chip ID a byte at a time; @id is untouched unless all of it reads. */
static void xburst_efuse_read_chip_id(u32 id[3])
{
	void __iomem *ctrl = (void __iomem *)XBURST_EFUSE_CTRL;
	void __iomem *cfg = (void __iomem *)XBURST_EFUSE_CFG;
	void __iomem *state = (void __iomem *)XBURST_EFUSE_STATE;
	void __iomem *data = (void __iomem *)XBURST_EFUSE_DATA;
	void __iomem *gate = (void __iomem *)XBURST_CPM_EFUSE_GATE;
	u32 old_gate = readl(gate);
	u32 old_cfg = readl(cfg);
	u32 val[3] = {};
	int i, ret = 0;

	writel(old_gate & ~EFUSE_GATE, gate);
	writel(EFUSE_CFG_RD_ADJ_MAX, cfg);

	for (i = 0; i < XBURST_CHIP_ID_LEN && !ret; i++) {
		writel(0, state);
		writel(EFUSE_CTRL_ADDR(i) | EFUSE_CTRL_RD_EN, ctrl);
		ret = wait_for_bit_le32(state, EFUSE_STATE_RD_DONE, true, 10,
					false);
		val[i / 4] |= (readl(data) & 0xff) << (i % 4 * 8);
	}

	writel(0, state);
	writel(old_cfg, cfg);
	writel(old_gate, gate);

	if (ret)
		return;

	for (i = 0; i < 3; i++)
		id[i] = val[i];
}

void xburst_chip_id(u32 s[4])
{
	xburst_chip_serial(s);

	/* The T20's memory-mapped copy reads zero where the chip ID is. */
	if (IS_ENABLED(CONFIG_SOC_T10) || IS_ENABLED(CONFIG_SOC_T20))
		xburst_efuse_read_chip_id(s);
}
