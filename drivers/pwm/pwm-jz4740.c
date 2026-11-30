// SPDX-License-Identifier: GPL-2.0+
/*
 * PWM outputs of the Ingenic timer/counter unit (TCU)
 *
 * A channel counts its clock from 0 to TDFR and wraps, so a period is
 * TDFR + 1 ticks. With TCSR.PWM_EN set the output is at the level of
 * TCSR.INITL from 0 to TDHR and at the other level above; it never leaves
 * INITL when TDHR is past TDFR. With PWM_EN clear it is at INITL.
 */

#include <clk.h>
#include <div64.h>
#include <dm.h>
#include <pwm.h>
#include <asm/io.h>
#include <dm/device_compat.h>
#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/time.h>

#define TCU_TESR		0x14
#define TCU_TECR		0x18
#define TCU_TSCR		0x3c
#define TCU_TDFR(ch)		(0x40 + (ch) * 0x10)
#define TCU_TDHR(ch)		(0x44 + (ch) * 0x10)
#define TCU_TCNT(ch)		(0x48 + (ch) * 0x10)
#define TCU_TCSR(ch)		(0x4c + (ch) * 0x10)

#define TCSR_EXT_EN		BIT(2)
#define TCSR_PRESCALE		GENMASK(5, 3)
#define TCSR_PWM_EN		BIT(7)
#define TCSR_PWM_INITL_HIGH	BIT(8)

#define TCU_MAX_CHANNELS	8
/* The prescaler divides by 4 ^ n */
#define TCU_PRESCALE_MAX	5
/* One less than the counter allows, so that TDHR_NEVER is past any TDFR */
#define TCU_PERIOD_MAX		0xffff
#define TDHR_NEVER		0xffff

/* EXTAL, for a phase that has no clock driver to ask */
#define TCU_EXT_RATE		24000000

struct jz4740_pwm_channel {
	u32 period;		/* in ticks; 0 until configured */
	u32 duty;
	u8 prescale;
	bool invert;
	bool enabled;
};

struct jz4740_pwm_priv {
	void __iomem *base;
	ulong rate;
	u32 mask;
	struct jz4740_pwm_channel chan[TCU_MAX_CHANNELS];
};

static int jz4740_pwm_channel(struct udevice *dev, uint channel,
			      struct jz4740_pwm_channel **chan)
{
	struct jz4740_pwm_priv *priv = dev_get_priv(dev);

	if (channel >= dev_get_driver_data(dev))
		return -EINVAL;
	if (!(priv->mask & BIT(channel)))
		return -EBUSY;

	*chan = &priv->chan[channel];

	return 0;
}

/*
 * The duty time is the INITL part of the period, which is one tick at
 * least: a duty time of none is the other level with no change of it, and
 * so is a channel that is off.
 */
static void jz4740_pwm_write_tcsr(struct jz4740_pwm_priv *priv, uint channel)
{
	const struct jz4740_pwm_channel *chan = &priv->chan[channel];
	bool on = chan->enabled && chan->duty;
	u32 tcsr = TCSR_EXT_EN | FIELD_PREP(TCSR_PRESCALE, chan->prescale);

	if (chan->enabled)
		tcsr |= TCSR_PWM_EN;
	if (on != chan->invert)
		tcsr |= TCSR_PWM_INITL_HIGH;

	writel(tcsr, priv->base + TCU_TCSR(channel));
}

static int jz4740_pwm_set_config(struct udevice *dev, uint channel,
				 uint period_ns, uint duty_ns)
{
	struct jz4740_pwm_priv *priv = dev_get_priv(dev);
	struct jz4740_pwm_channel *chan;
	u32 prescale, period, duty;
	ulong rate;
	int ret;

	ret = jz4740_pwm_channel(dev, channel, &chan);
	if (ret)
		return ret;
	if (duty_ns > period_ns)
		return -EINVAL;

	for (prescale = 0; ; prescale++) {
		rate = priv->rate >> (2 * prescale);
		period = DIV_ROUND_CLOSEST_ULL((u64)rate * period_ns,
					       NSEC_PER_SEC);
		if (period <= TCU_PERIOD_MAX)
			break;
		if (prescale == TCU_PRESCALE_MAX)
			return -EINVAL;
	}
	if (period < 2)
		return -EINVAL;

	duty = DIV_ROUND_CLOSEST_ULL((u64)rate * duty_ns, NSEC_PER_SEC);

	chan->prescale = prescale;
	chan->period = period;
	chan->duty = min(duty, period);

	/* A count left above the new TDFR would run on to 0xffff first */
	writel(0, priv->base + TCU_TCNT(channel));
	writel(period - 1, priv->base + TCU_TDFR(channel));
	writel(chan->duty && chan->duty < period ? chan->duty - 1 : TDHR_NEVER,
	       priv->base + TCU_TDHR(channel));
	jz4740_pwm_write_tcsr(priv, channel);

	return 0;
}

static int jz4740_pwm_set_enable(struct udevice *dev, uint channel,
				 bool enable)
{
	struct jz4740_pwm_priv *priv = dev_get_priv(dev);
	struct jz4740_pwm_channel *chan;
	int ret;

	ret = jz4740_pwm_channel(dev, channel, &chan);
	if (ret)
		return ret;
	if (enable && !chan->period)
		return -EINVAL;

	chan->enabled = enable;

	if (enable) {
		writel(BIT(channel), priv->base + TCU_TSCR);
		jz4740_pwm_write_tcsr(priv, channel);
		writel(BIT(channel), priv->base + TCU_TESR);
	} else {
		/* PWM_EN first: the counter runs on to the end of its period */
		jz4740_pwm_write_tcsr(priv, channel);
		writel(BIT(channel), priv->base + TCU_TECR);
	}

	return 0;
}

static int jz4740_pwm_set_invert(struct udevice *dev, uint channel,
				 bool polarity)
{
	struct jz4740_pwm_priv *priv = dev_get_priv(dev);
	struct jz4740_pwm_channel *chan;
	int ret;

	ret = jz4740_pwm_channel(dev, channel, &chan);
	if (ret)
		return ret;

	chan->invert = polarity;
	jz4740_pwm_write_tcsr(priv, channel);

	return 0;
}

static int jz4740_pwm_clocks(struct udevice *tcu, ulong *rate)
{
	struct clk clk;
	int ret;

	if (!CONFIG_IS_ENABLED(CLK)) {
		*rate = TCU_EXT_RATE;
		return 0;
	}

	ret = clk_get_by_name(tcu, "tcu", &clk);
	if (ret)
		return ret;
	ret = clk_enable(&clk);
	if (ret)
		return ret;

	ret = clk_get_by_name(tcu, "ext", &clk);
	if (ret)
		return ret;
	*rate = clk_get_rate(&clk);
	if (IS_ERR_VALUE(*rate) || !*rate)
		return -EINVAL;

	return 0;
}

static int jz4740_pwm_probe(struct udevice *dev)
{
	struct jz4740_pwm_priv *priv = dev_get_priv(dev);
	struct udevice *tcu = dev_get_parent(dev);
	int ret;

	/* The enable and stop registers are the TCU's, outside this node's */
	priv->base = dev_remap_addr(tcu);
	if (!priv->base)
		return -EINVAL;

	ret = jz4740_pwm_clocks(tcu, &priv->rate);
	if (ret) {
		dev_err(dev, "no TCU clocks: %d\n", ret);
		return ret;
	}

	/*
	 * Linux keeps channels 0 and 1 for its system timer unless this
	 * property says otherwise. U-Boot does not use the TCU to keep time.
	 */
	priv->mask = dev_read_u32_default(tcu, "ingenic,pwm-channels-mask",
					  GENMASK(TCU_MAX_CHANNELS - 1, 0));

	return 0;
}

static const struct pwm_ops jz4740_pwm_ops = {
	.set_config = jz4740_pwm_set_config,
	.set_enable = jz4740_pwm_set_enable,
	.set_invert = jz4740_pwm_set_invert,
};

/* .data: the number of channels */
static const struct udevice_id jz4740_pwm_ids[] = {
	{ .compatible = "ingenic,t23-pwm", .data = 4 },
	{ .compatible = "ingenic,t31-pwm", .data = 4 },
	{ }
};

U_BOOT_DRIVER(jz4740_pwm) = {
	.name = "jz4740_pwm",
	.id = UCLASS_PWM,
	.of_match = jz4740_pwm_ids,
	.ops = &jz4740_pwm_ops,
	.probe = jz4740_pwm_probe,
	.priv_auto = sizeof(struct jz4740_pwm_priv),
};
