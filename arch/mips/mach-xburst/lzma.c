// SPDX-License-Identifier: GPL-2.0+
/*
 * Ingenic hardware LZMA decompressor (T23).
 *
 * The engine works on physical memory by itself: give it a source, a length
 * and a destination, start it and poll.
 */

#include <clk.h>
#include <cpu_func.h>
#include <dm.h>
#include <asm/cache.h>
#include <asm/io.h>
#include <linux/bitops.h>
#include <linux/iopoll.h>
#include <mach/lzma.h>

#define LZMA_CTRL		0x00
#define LZMA_CTRL_ENABLE	BIT(31)	/* writing 1 toggles it, 0 is ignored */
#define LZMA_CTRL_RESET		BIT(1)
#define LZMA_CTRL_START		BIT(0)
#define LZMA_CTRL_DONE_MASK	0xffff
#define LZMA_CTRL_DONE		0x4008
#define LZMA_SRC		0x04
#define LZMA_SRC_LEN		0x08
#define LZMA_DST		0x0c
#define LZMA_TIMEOUT		0x10
#define LZMA_OUT_LEN		0x14

/* On the T23 the engine lives inside the IVDC block, which must release it */
#define IVDC_LZMA_EN		0x5c

#define CPM_CLKGR1		((void __iomem *)0xb0000028)
#define CLKGR1_VPU		BIT(0)
#define CLKGR1_IVDC		BIT(3)

#define LZMA_TIMEOUT_CYCLES	0x4fffffff
#define LZMA_POLL_US		3000000

struct xburst_lzma_priv {
	void __iomem *base;
};

static void xburst_lzma_toggle(struct xburst_lzma_priv *priv, bool on)
{
	if (!!(readl(priv->base + LZMA_CTRL) & LZMA_CTRL_ENABLE) != on)
		writel(LZMA_CTRL_ENABLE, priv->base + LZMA_CTRL);
}

int xburst_lzma_decompress(const void *src, size_t len, void *dst,
			   size_t *dst_len)
{
	struct xburst_lzma_priv *priv;
	struct udevice *dev;
	u32 ctrl;
	int ret;

	ret = uclass_get_device_by_driver(UCLASS_MISC,
					  DM_DRIVER_GET(xburst_lzma), &dev);
	if (ret)
		return -ENODEV;
	priv = dev_get_priv(dev);

	flush_dcache_range((ulong)src, ALIGN((ulong)src + len, ARCH_DMA_MINALIGN));

	xburst_lzma_toggle(priv, true);
	writel(LZMA_CTRL_RESET, priv->base + LZMA_CTRL);
	writel(virt_to_phys((void *)src), priv->base + LZMA_SRC);
	writel(len, priv->base + LZMA_SRC_LEN);
	writel(virt_to_phys(dst), priv->base + LZMA_DST);
	writel(LZMA_CTRL_START, priv->base + LZMA_CTRL);
	writel(LZMA_TIMEOUT_CYCLES, priv->base + LZMA_TIMEOUT);

	ret = readl_poll_timeout(priv->base + LZMA_CTRL, ctrl,
				 !(ctrl & LZMA_CTRL_START), LZMA_POLL_US);
	if (!ret && (ctrl & LZMA_CTRL_DONE_MASK) != LZMA_CTRL_DONE)
		ret = -EIO;
	if (!ret) {
		*dst_len = readl(priv->base + LZMA_OUT_LEN);
		invalidate_dcache_range((ulong)dst,
					ALIGN((ulong)dst + *dst_len,
					      ARCH_DMA_MINALIGN));
	}
	xburst_lzma_toggle(priv, false);

	return ret;
}

static int xburst_lzma_probe(struct udevice *dev)
{
	struct xburst_lzma_priv *priv = dev_get_priv(dev);
	void __iomem *ivdc;
	struct clk_bulk clks;
	int ret;

	priv->base = dev_remap_addr_name(dev, "lzma");
	ivdc = dev_remap_addr_name(dev, "ivdc");
	if (!priv->base || !ivdc)
		return -EINVAL;

	if (CONFIG_IS_ENABLED(CLK)) {
		ret = clk_get_bulk(dev, &clks);
		if (ret)
			return ret;
		ret = clk_enable_bulk(&clks);
		if (ret)
			return ret;
	} else {
		/* SPL runs without the clock driver: open both gates by hand */
		clrbits_le32(CPM_CLKGR1, CLKGR1_VPU | CLKGR1_IVDC);
	}

	writel(1, ivdc + IVDC_LZMA_EN);

	return 0;
}

static const struct udevice_id xburst_lzma_ids[] = {
	{ .compatible = "ingenic,t23-lzma" },
	{ }
};

U_BOOT_DRIVER(xburst_lzma) = {
	.name		= "xburst_lzma",
	.id		= UCLASS_MISC,
	.of_match	= xburst_lzma_ids,
	.probe		= xburst_lzma_probe,
	.priv_auto	= sizeof(struct xburst_lzma_priv),
};
