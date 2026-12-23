// SPDX-License-Identifier: GPL-2.0+
/*
 * Ingenic A1 glue for the Synopsys DWC_ether_xgmac driver.
 *
 * The A1 "XGMAC" is a Synopsys DWC_ether_xgmac core (v2.10). The
 * generic XGMAC bring-up - DMA reset, descriptors, MAC/MTL config,
 * MDIO - is done by dwc_eth_xgmac.c. The A1 only needs SoC glue:
 *
 *  - enable the GMAC CGU clock and set the RMII/RGMII reference rate;
 *  - program the SoC MAC PHY-interface mode register (RMII vs RGMII),
 *    whose address comes from the "ingenic,mode-reg" DT property;
 *  - hard-reset the external PHY once at probe via its reset GPIO.
 */

#include <clk.h>
#include <dm.h>
#include <errno.h>
#include <log.h>
#include <net.h>
#include <phy.h>
#include <reset.h>
#include <asm/gpio.h>
#include <asm/io.h>
#include <asm/addrspace.h>
#include <linux/delay.h>
#include <dm/device_compat.h>
#include "dwc_eth_xgmac.h"

/* CPM MACxPHYC interface-mode register: low 2 bits 1 = RGMII, 2 = RMII. */
#define A1_XGMAC_MODE_MASK	0x3
#define A1_XGMAC_MODE_RGMII	1
#define A1_XGMAC_MODE_RMII	2

/*
 * The GMAC needs three CGU dividers running, all sourced from EPLL,
 * or its register/MDIO block is unresponsive. All three are DT clocks
 * owned by clk-a1 (MAC0CDR, MAC0TXCDR, MAC0PTPCDR). RMII rates:
 * 50 MHz refclk, 25 MHz TX, 50 MHz PTP.
 */
#define A1_XGMAC_RMII_REFCLK	50000000
#define A1_XGMAC_TX_CLK		25000000
#define A1_XGMAC_PTP_CLK	50000000

static int xgmac_probe_resources_a1(struct udevice *dev)
{
	struct xgmac_priv *xgmac = dev_get_priv(dev);
	phy_interface_t interface;
	u32 mode_reg, mode_val;
	int ret;

	interface = xgmac->config->interface(dev);
	switch (interface) {
	case PHY_INTERFACE_MODE_RMII:
		mode_val = A1_XGMAC_MODE_RMII;
		break;
	case PHY_INTERFACE_MODE_RGMII:
	case PHY_INTERFACE_MODE_RGMII_ID:
	case PHY_INTERFACE_MODE_RGMII_RXID:
	case PHY_INTERFACE_MODE_RGMII_TXID:
		mode_val = A1_XGMAC_MODE_RGMII;
		break;
	default:
		dev_err(dev, "unsupported phy-mode %d\n", interface);
		return -EINVAL;
	}

	/* Program the SoC MAC PHY-interface mode register (CPM MACxPHYC). */
	ret = dev_read_u32(dev, "ingenic,mode-reg", &mode_reg);
	if (ret) {
		dev_err(dev, "missing ingenic,mode-reg\n");
		return ret;
	}
	clrsetbits_le32((void __iomem *)(uintptr_t)mode_reg,
			A1_XGMAC_MODE_MASK, mode_val);

	ret = clk_get_by_index(dev, 0, &xgmac->clk_common);
	if (ret) {
		dev_err(dev, "failed to get GMAC clock: %d\n", ret);
		return ret;
	}
	ret = clk_get_by_index(dev, 1, &xgmac->clk_tx);
	if (ret) {
		dev_err(dev, "failed to get GMAC TX clock: %d\n", ret);
		return ret;
	}
	ret = clk_get_by_index(dev, 2, &xgmac->clk_ptp_ref);
	if (ret) {
		dev_err(dev, "failed to get GMAC PTP clock: %d\n", ret);
		return ret;
	}

	/*
	 * The A1 has no cache-coherent DMA path. Re-point the XGMAC
	 * descriptor rings and packet buffers at the uncached KSEG1
	 * window so the CPU and the DMA engine always agree on memory
	 * contents - the vendor a1_xgmac.c does the same. virt_to_phys()
	 * still yields the correct physical address from a KSEG1 pointer.
	 *
	 * Write the KSEG0 lines back first: the heap's zero fill can still be
	 * dirty in the L1, and its eviction would clear live descriptors. The
	 * core's own flush does not do it, cache operations on a KSEG1 address
	 * have no effect.
	 */
	xgmac_flush_buffer_generic(xgmac->tx_descs,
				   XGMAC_DESCRIPTORS_TX * xgmac->desc_size);
	xgmac_flush_buffer_generic(xgmac->rx_descs,
				   XGMAC_DESCRIPTORS_RX * xgmac->desc_size);
	xgmac_flush_buffer_generic(xgmac->tx_dma_buf, XGMAC_MAX_PACKET_SIZE);
	xgmac_flush_buffer_generic(xgmac->rx_dma_buf, XGMAC_RX_BUFFER_SIZE);

	xgmac->tx_descs   = (void *)CKSEG1ADDR((unsigned long)xgmac->tx_descs);
	xgmac->rx_descs   = (void *)CKSEG1ADDR((unsigned long)xgmac->rx_descs);
	xgmac->tx_dma_buf = (void *)CKSEG1ADDR((unsigned long)xgmac->tx_dma_buf);
	xgmac->rx_dma_buf = (void *)CKSEG1ADDR((unsigned long)xgmac->rx_dma_buf);

	return 0;
}

/*
 * Hard-reset the PHY once, after its RMII reference clock starts. Not
 * from xgmac_start(): that runs for every network command, but
 * phy_config() only for the first. After a USB-boot power-on the
 * DP83825I never links without this; a BMCR reset does not clear it.
 */
static int xgmac_reset_phy_a1(struct udevice *dev)
{
	return phy_gpio_reset(dev);
}

static int xgmac_start_clks_a1(struct udevice *dev)
{
	struct xgmac_priv *xgmac = dev_get_priv(dev);
	int ret;

	ret = clk_enable(&xgmac->clk_common);
	if (ret && ret != -ENOSYS && ret != -ENOTSUPP)
		return ret;

	clk_set_rate(&xgmac->clk_common, A1_XGMAC_RMII_REFCLK);
	clk_set_rate(&xgmac->clk_tx, A1_XGMAC_TX_CLK);
	clk_set_rate(&xgmac->clk_ptp_ref, A1_XGMAC_PTP_CLK);

	return xgmac_reset_phy_a1(dev);
}

static int xgmac_stop_clks_a1(struct udevice *dev)
{
	struct xgmac_priv *xgmac = dev_get_priv(dev);

	clk_disable(&xgmac->clk_common);

	return 0;
}

static int xgmac_get_enetaddr_a1(struct udevice *dev)
{
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct xgmac_priv *xgmac = dev_get_priv(dev);
	u32 hi_addr, lo_addr;

	lo_addr = readl(&xgmac->mac_regs->address0_low);
	hi_addr = readl(&xgmac->mac_regs->address0_high);

	pdata->enetaddr[0] = lo_addr & 0xff;
	pdata->enetaddr[1] = (lo_addr >> 8) & 0xff;
	pdata->enetaddr[2] = (lo_addr >> 16) & 0xff;
	pdata->enetaddr[3] = (lo_addr >> 24) & 0xff;
	pdata->enetaddr[4] = hi_addr & 0xff;
	pdata->enetaddr[5] = (hi_addr >> 8) & 0xff;

	/* Non-zero return -> caller falls back to the env / random MAC. */
	return !is_valid_ethaddr(pdata->enetaddr);
}

static int xgmac_remove_resources_a1(struct udevice *dev)
{
	struct xgmac_priv *xgmac = dev_get_priv(dev);

	/* Undo the KSEG1 aliasing so the core can free() the originals. */
	xgmac->tx_descs   = (void *)CKSEG0ADDR((unsigned long)xgmac->tx_descs);
	xgmac->rx_descs   = (void *)CKSEG0ADDR((unsigned long)xgmac->rx_descs);
	xgmac->tx_dma_buf = (void *)CKSEG0ADDR((unsigned long)xgmac->tx_dma_buf);
	xgmac->rx_dma_buf = (void *)CKSEG0ADDR((unsigned long)xgmac->rx_dma_buf);

	return 0;
}

static struct xgmac_ops xgmac_a1_ops = {
	.xgmac_inval_desc = xgmac_inval_desc_generic,
	.xgmac_flush_desc = xgmac_flush_desc_generic,
	.xgmac_inval_buffer = xgmac_inval_buffer_generic,
	.xgmac_flush_buffer = xgmac_flush_buffer_generic,
	.xgmac_probe_resources = xgmac_probe_resources_a1,
	.xgmac_remove_resources = xgmac_remove_resources_a1,
	.xgmac_stop_resets = xgmac_null_ops,
	.xgmac_start_resets = xgmac_null_ops,
	.xgmac_stop_clks = xgmac_stop_clks_a1,
	.xgmac_start_clks = xgmac_start_clks_a1,
	.xgmac_calibrate_pads = xgmac_null_ops,
	.xgmac_disable_calibration = xgmac_null_ops,
	.xgmac_get_enetaddr = xgmac_get_enetaddr_a1,
};

struct xgmac_config xgmac_a1_config = {
	.reg_access_always_ok = false,
	.swr_wait = 50,
	.config_mac = XGMAC_MAC_RXQ_CTRL0_RXQ0EN_ENABLED_DCB,
	.config_mac_mdio = XGMAC_MAC_MDIO_ADDRESS_CR_400_500,
	.axi_bus_width = XGMAC_AXI_WIDTH_64,
	/*
	 * A1 DMA: no EAME (32-bit addressing only), a single outstanding
	 * read/write and 32-beat bursts. Mirrors the vendor a1_xgmac.c,
	 * which leaves EAME off; the mainline default (EAME + max OSR)
	 * stalls the A1 AXI bus as soon as the DMA runs.
	 */
	.dma_sysbus_mode = (1 << XGMAC_DMA_SYSBUS_MODE_WR_OSR_LMT_SHIFT) |
			   (1 << XGMAC_DMA_SYSBUS_MODE_RD_OSR_LMT_SHIFT) |
			   XGMAC_DMA_SYSBUS_MODE_UNDEF |
			   XGMAC_DMA_SYSBUS_MODE_BLEN32,
	.interface = dev_read_phy_mode,
	.ops = &xgmac_a1_ops,
};
