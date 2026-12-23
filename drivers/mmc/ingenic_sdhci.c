// SPDX-License-Identifier: GPL-2.0+
/*
 * Ingenic T-series SDHCI host glue.
 *
 * Standard SDHCI v4.20 core, driven entirely through drivers/mmc/sdhci.c.
 * Quirks below keep the controller in 3.3 V SD-legacy mode; the card
 * clock is set through the SoC clock driver, which programs the MSC CDR.
 */

#include <clk.h>
#include <dm.h>
#include <mapmem.h>
#include <mmc.h>
#include <sdhci.h>
#include <linux/bitops.h>
#include <linux/err.h>

struct ingenic_sdhci_plat {
	struct mmc_config cfg;
	struct mmc mmc;
	struct clk clk;
};

/*
 * The SDHCI SDCLK divider is not wired on this IP: the card clock comes
 * only from the MSC CGU divider. On SoCs whose clock driver can reach
 * the 100-400 kHz identification rate (INGENIC_SDHCI_CLK_FOLLOWS_IOS),
 * every clock change goes to the CGU; elsewhere the CGU stays at the
 * operating rate set at probe, and card init runs at that rate.
 */
#define INGENIC_SDHCI_CLK_FOLLOWS_IOS	BIT(0)

/* After sdhci_set_clock(), so the SDHCI internal clock is on again. */
static int ingenic_sdhci_set_ios_post(struct sdhci_host *host)
{
	struct mmc *mmc = host->mmc;
	struct ingenic_sdhci_plat *plat = dev_get_plat(mmc->dev);
	ulong rate;

	if (!mmc->clock || mmc->clk_disable)
		return 0;

	rate = clk_set_rate(&plat->clk, mmc->clock);
	if (IS_ERR_VALUE(rate))
		return rate;

	return 0;
}

static const struct sdhci_ops ingenic_sdhci_clk_ops = {
	.set_ios_post	= ingenic_sdhci_set_ios_post,
};

static int ingenic_sdhci_probe(struct udevice *dev)
{
	struct mmc_uclass_priv *upriv = dev_get_uclass_priv(dev);
	struct ingenic_sdhci_plat *plat = dev_get_plat(dev);
	struct sdhci_host *host = dev_get_priv(dev);
	struct clk *clk = &plat->clk;
	int ret;

	host->name	= dev->name;
	host->ioaddr	= map_physmem(dev_read_addr(dev), 0x10000,
				      MAP_NOCACHE);
	host->mmc	= &plat->mmc;
	host->mmc->dev	= dev;
	host->mmc->priv	= host;

	/* 3.3 V SD legacy only on this controller. */
	host->quirks	= SDHCI_QUIRK_BROKEN_HISPD_MODE |
			  SDHCI_QUIRK_NO_1_8_V |
			  SDHCI_QUIRK_BROKEN_VOLTAGE |
			  SDHCI_QUIRK_WAIT_SEND_CMD |
			  SDHCI_QUIRK_WAIT_AFTER_RESET;
	host->voltages	= MMC_VDD_32_33 | MMC_VDD_33_34;

	ret = clk_get_by_name(dev, "mmc", clk);
	if (ret)
		return ret;
	ret = clk_enable(clk);
	if (ret)
		return ret;

	/*
	 * Enable the SDHCI internal clock (CLOCK_CONTROL = 0x07) before
	 * touching the MSC CGU divisor. The CPM busy bit otherwise hangs
	 * after the SDHCI controller's "clock off" state.
	 */
	sdhci_writew(host, SDHCI_CLOCK_INT_EN | SDHCI_CLOCK_INT_STABLE |
			   SDHCI_CLOCK_CARD_EN, SDHCI_CLOCK_CONTROL);

	clk_set_rate(clk, 25000000);
	host->max_clk	= clk_get_rate(clk);
	if (dev_get_driver_data(dev) & INGENIC_SDHCI_CLK_FOLLOWS_IOS)
		host->ops = &ingenic_sdhci_clk_ops;

	ret = mmc_of_parse(dev, &plat->cfg);
	if (ret)
		return ret;

	ret = sdhci_setup_cfg(&plat->cfg, host, 25000000, 200000);
	if (ret)
		return ret;

	upriv->mmc = host->mmc;

	return sdhci_probe(dev);
}

static int ingenic_sdhci_bind(struct udevice *dev)
{
	struct ingenic_sdhci_plat *plat = dev_get_plat(dev);

	return mmc_bind(dev, &plat->mmc, &plat->cfg);
}

static const struct udevice_id ingenic_sdhci_ids[] = {
	{ .compatible = "ingenic,a1-mmc" },
	{ .compatible = "ingenic,t32-mmc",
	  .data = INGENIC_SDHCI_CLK_FOLLOWS_IOS },
	{ .compatible = "ingenic,t33-mmc",
	  .data = INGENIC_SDHCI_CLK_FOLLOWS_IOS },
	{ .compatible = "ingenic,t40-mmc" },
	{ .compatible = "ingenic,t41-mmc" },
	{ }
};

U_BOOT_DRIVER(ingenic_sdhci) = {
	.name		= "ingenic_sdhci",
	.id		= UCLASS_MMC,
	.of_match	= ingenic_sdhci_ids,
	.ops		= &sdhci_ops,
	.bind		= ingenic_sdhci_bind,
	.probe		= ingenic_sdhci_probe,
	.priv_auto	= sizeof(struct sdhci_host),
	.plat_auto	= sizeof(struct ingenic_sdhci_plat),
};
