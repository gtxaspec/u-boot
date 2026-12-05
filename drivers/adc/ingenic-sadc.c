// SPDX-License-Identifier: GPL-2.0+
/*
 * Ingenic T23/T30/T31 SAR A/D controller (SADC)
 *
 * Single conversions on the auxiliary inputs. The converter is powered
 * up for each conversion and down again once its sample is read.
 */

#include <adc.h>
#include <clk.h>
#include <dm.h>
#include <asm/io.h>
#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/delay.h>

#define SADC_ADENA		0x00
#define SADC_ADENA_POWER	BIT(15)	/* set: powered down */
#define SADC_ADCTRL		0x08
#define SADC_ADCTRL_MASK_ALL	GENMASK(7, 0)
#define SADC_ADSTATE		0x0c
#define SADC_ADATA(ch)		(0x10 + ((ch) / 2) * 4)
#define SADC_ADATA_SHIFT(ch)	(((ch) % 2) * 16)
#define SADC_ADATA_MASK		GENMASK(9, 0)

#define SADC_ADCLK		0x20
#define SADC_ADCLK_CLKDIV	GENMASK(7, 0)
#define SADC_ADCLK_CLKDIV_US	GENMASK(15, 8)

/*
 * The T23 vendor loader's divider: 96.8 kHz from the 24 MHz EXCLK. The T31's
 * writes it to a register that does not divide the clock (measured on a
 * T31X), so that part has always run from the reset value, and still does.
 */
#define SADC_CLKDIV		247
#define SADC_CLKDIV_US		1

#define SADC_POWER_UP_MS	2
#define SADC_TIMEOUT_US		20000

struct ingenic_sadc_data {
	bool set_clkdiv;
	unsigned int channels;
};

struct ingenic_sadc_priv {
	void __iomem *base;
	const struct ingenic_sadc_data *data;
};

static int ingenic_sadc_start_channel(struct udevice *dev, int channel)
{
	struct ingenic_sadc_priv *priv = dev_get_priv(dev);

	/* The flag of an earlier conversion would pass for this one */
	writel(BIT(channel), priv->base + SADC_ADSTATE);

	/*
	 * A channel enabled while the converter is powered down never
	 * converts and its enable bit sticks until reset.
	 */
	clrbits_le32(priv->base + SADC_ADENA, SADC_ADENA_POWER);
	mdelay(SADC_POWER_UP_MS);
	setbits_le32(priv->base + SADC_ADENA, BIT(channel));

	return 0;
}

static int ingenic_sadc_stop(struct udevice *dev)
{
	struct ingenic_sadc_priv *priv = dev_get_priv(dev);

	clrbits_le32(priv->base + SADC_ADENA,
		     GENMASK(priv->data->channels - 1, 0));
	setbits_le32(priv->base + SADC_ADENA, SADC_ADENA_POWER);

	return 0;
}

static int ingenic_sadc_channel_data(struct udevice *dev, int channel,
				     unsigned int *data)
{
	struct ingenic_sadc_priv *priv = dev_get_priv(dev);

	if (!(readl(priv->base + SADC_ADSTATE) & BIT(channel)))
		return -EBUSY;

	*data = (readl(priv->base + SADC_ADATA(channel)) >>
		 SADC_ADATA_SHIFT(channel)) & SADC_ADATA_MASK;

	/* The uclass does not stop a single conversion itself */
	return ingenic_sadc_stop(dev);
}

static int ingenic_sadc_probe(struct udevice *dev)
{
	struct adc_uclass_plat *uc_pdata = dev_get_uclass_plat(dev);
	struct ingenic_sadc_priv *priv = dev_get_priv(dev);
	struct clk clk;
	int ret;

	priv->data = (const struct ingenic_sadc_data *)dev_get_driver_data(dev);
	priv->base = dev_remap_addr(dev);
	if (!priv->base)
		return -EINVAL;

	ret = clk_get_by_index(dev, 0, &clk);
	if (ret)
		return ret;

	ret = clk_enable(&clk);
	if (ret)
		return ret;

	writel(SADC_ADENA_POWER, priv->base + SADC_ADENA);
	writel(SADC_ADCTRL_MASK_ALL, priv->base + SADC_ADCTRL);
	if (priv->data->set_clkdiv)
		writel(FIELD_PREP(SADC_ADCLK_CLKDIV, SADC_CLKDIV) |
		       FIELD_PREP(SADC_ADCLK_CLKDIV_US, SADC_CLKDIV_US),
		       priv->base + SADC_ADCLK);

	uc_pdata->data_mask = SADC_ADATA_MASK;
	uc_pdata->data_format = ADC_DATA_FORMAT_BIN;
	uc_pdata->data_timeout_us = SADC_TIMEOUT_US;
	uc_pdata->channel_mask = GENMASK(priv->data->channels - 1, 0);

	return 0;
}

static const struct adc_ops ingenic_sadc_ops = {
	.start_channel = ingenic_sadc_start_channel,
	.channel_data = ingenic_sadc_channel_data,
	.stop = ingenic_sadc_stop,
};

static const struct ingenic_sadc_data t23_sadc_data = {
	.set_clkdiv = true,
	.channels = 1,
};

static const struct ingenic_sadc_data t30_sadc_data = {
	.channels = 1,
};

static const struct ingenic_sadc_data t31_sadc_data = {
	.channels = 3,
};

static const struct udevice_id ingenic_sadc_ids[] = {
	{ .compatible = "ingenic,t23-adc", .data = (ulong)&t23_sadc_data },
	{ .compatible = "ingenic,t30-adc", .data = (ulong)&t30_sadc_data },
	{ .compatible = "ingenic,t31-adc", .data = (ulong)&t31_sadc_data },
	{ }
};

U_BOOT_DRIVER(ingenic_sadc) = {
	.name = "ingenic_sadc",
	.id = UCLASS_ADC,
	.of_match = ingenic_sadc_ids,
	.ops = &ingenic_sadc_ops,
	.probe = ingenic_sadc_probe,
	.priv_auto = sizeof(struct ingenic_sadc_priv),
};
