// SPDX-License-Identifier: GPL-2.0+
/*
 * Ingenic I2C controller, as found in the X1000 and the T series
 *
 * Timing follows the Linux driver, drivers/i2c/busses/i2c-jz4780.c.
 */

#include <clk.h>
#include <dm.h>
#include <i2c.h>
#include <time.h>
#include <asm/io.h>
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/iopoll.h>
#include <linux/kernel.h>

#define I2C_CTRL		0x00
#define I2C_CTRL_SLVDIS		BIT(6)
#define I2C_CTRL_REST		BIT(5)
#define I2C_CTRL_SPDF		BIT(2)
#define I2C_CTRL_SPDS		BIT(1)
#define I2C_CTRL_MD		BIT(0)
#define I2C_TAR			0x04
#define I2C_TAR_10BIT		BIT(12)
#define I2C_TAR_ADDR_MASK	GENMASK(9, 0)
#define I2C_DC			0x10
#define I2C_DC_STOP		BIT(9)
#define I2C_DC_READ		BIT(8)
#define I2C_SHCNT		0x14
#define I2C_SLCNT		0x18
#define I2C_FHCNT		0x1c
#define I2C_FLCNT		0x20
#define I2C_INTM		0x30
#define I2C_RINTST		0x34
#define I2C_INT_TXABT		BIT(6)
#define I2C_CINTR		0x40
#define I2C_ENB			0x6c
#define I2C_STA			0x70
#define I2C_STA_MSTACT		BIT(5)
#define I2C_STA_RFNE		BIT(3)
#define I2C_STA_TFE		BIT(2)
#define I2C_STA_TFNF		BIT(1)
#define I2C_SDAHD		0x7c
#define I2C_TXABRT		0x80
#define I2C_SDASU		0x94
#define I2C_ENSTA		0x9c

#define I2C_TIMEOUT_US		100000

struct ingenic_i2c_priv {
	void __iomem *base;
	struct clk clk;
};

static int ingenic_i2c_enable(struct ingenic_i2c_priv *priv, bool enable)
{
	u32 val;

	writel(enable, priv->base + I2C_ENB);

	return readl_poll_timeout(priv->base + I2C_ENSTA, val,
				  (val & 1) == enable, I2C_TIMEOUT_US);
}

static int ingenic_i2c_set_bus_speed(struct udevice *bus, unsigned int speed)
{
	struct ingenic_i2c_priv *priv = dev_get_priv(bus);
	u32 khz = clk_get_rate(&priv->clk) / 1000;
	u32 period, high, low;
	int setup, hold;

	if (!speed || speed > I2C_SPEED_FAST_RATE)
		return -EINVAL;

	ingenic_i2c_enable(priv, false);

	/*
	 * The shortest low and high times are 4.7 and 4.0 us in standard mode
	 * and 1.3 and 0.6 us in fast mode. The controller adds eight cycles
	 * to the high count and one to the low count.
	 */
	period = khz * 1000 / speed;
	if (speed <= I2C_SPEED_STANDARD_RATE) {
		high = period * 4000 / (4700 + 4000);
		low = period - high;
		writel(I2C_CTRL_SPDS | I2C_CTRL_REST | I2C_CTRL_SLVDIS |
		       I2C_CTRL_MD, priv->base + I2C_CTRL);
		writel(max_t(int, high - 8, 6), priv->base + I2C_SHCNT);
		writel(max_t(int, low - 1, 8), priv->base + I2C_SLCNT);
		setup = 300;
		hold = 400;
	} else {
		high = period * 600 / (1300 + 600);
		low = period - high;
		writel(I2C_CTRL_SPDF | I2C_CTRL_REST | I2C_CTRL_SLVDIS |
		       I2C_CTRL_MD, priv->base + I2C_CTRL);
		writel(max_t(int, high - 8, 6), priv->base + I2C_FHCNT);
		writel(max_t(int, low - 1, 8), priv->base + I2C_FLCNT);
		setup = 450;
		hold = 450;
	}

	/* Data setup and hold times, in nanoseconds above, in cycles here */
	setup = setup * khz / 1000000 + 1;
	hold = hold * khz / 1000000 - 1;
	writel(clamp(setup, 1, 255), priv->base + I2C_SDASU);
	writel(clamp(hold, 0, 255), priv->base + I2C_SDAHD);

	writel(0, priv->base + I2C_INTM);

	return ingenic_i2c_enable(priv, true);
}

/* Wait for a status bit, giving up early when the chip did not answer */
static int ingenic_i2c_wait(struct ingenic_i2c_priv *priv, u32 bit)
{
	ulong start = timer_get_us();

	while (!(readl(priv->base + I2C_STA) & bit)) {
		if (readl(priv->base + I2C_RINTST) & I2C_INT_TXABT)
			return -EREMOTEIO;
		if (timer_get_us() - start > I2C_TIMEOUT_US)
			return -ETIMEDOUT;
	}

	return 0;
}

static int ingenic_i2c_xfer(struct udevice *bus, struct i2c_msg *msg,
			    int nmsgs)
{
	struct ingenic_i2c_priv *priv = dev_get_priv(bus);
	u32 val, cmd;
	int ret, i;

	ret = readl_poll_timeout(priv->base + I2C_STA, val,
				 !(val & I2C_STA_MSTACT), I2C_TIMEOUT_US);
	if (ret)
		return ret;

	clrsetbits_le32(priv->base + I2C_TAR,
			I2C_TAR_10BIT | I2C_TAR_ADDR_MASK, msg->addr);
	readl(priv->base + I2C_CINTR);

	/*
	 * The controller starts a transfer with the first byte queued, repeats
	 * the start when the direction changes, and stops after the byte that
	 * carries the stop flag.
	 */
	for (; nmsgs > 0; nmsgs--, msg++) {
		for (i = 0; i < msg->len; i++) {
			ret = ingenic_i2c_wait(priv, I2C_STA_TFNF);
			if (ret)
				goto out;

			cmd = msg->flags & I2C_M_RD ? I2C_DC_READ : msg->buf[i];
			if (nmsgs == 1 && i == msg->len - 1)
				cmd |= I2C_DC_STOP;
			writel(cmd, priv->base + I2C_DC);

			if (!(msg->flags & I2C_M_RD))
				continue;

			ret = ingenic_i2c_wait(priv, I2C_STA_RFNE);
			if (ret)
				goto out;
			msg->buf[i] = readl(priv->base + I2C_DC);
		}
	}

	ret = ingenic_i2c_wait(priv, I2C_STA_TFE);
	if (ret)
		goto out;
	ret = readl_poll_timeout(priv->base + I2C_STA, val,
				 !(val & I2C_STA_MSTACT), I2C_TIMEOUT_US);
	if (!ret && (readl(priv->base + I2C_RINTST) & I2C_INT_TXABT))
		ret = -EREMOTEIO;

out:
	if (ret) {
		/* Drop what is still queued and release the bus */
		ingenic_i2c_enable(priv, false);
		readl(priv->base + I2C_CINTR);
		ingenic_i2c_enable(priv, true);
	}

	return ret;
}

/* An address alone cannot be sent: read one byte to see who answers */
static int ingenic_i2c_probe_chip(struct udevice *bus, uint chip_addr,
				  uint chip_flags)
{
	u8 byte;
	struct i2c_msg msg = {
		.addr = chip_addr,
		.flags = I2C_M_RD,
		.len = 1,
		.buf = &byte,
	};

	return ingenic_i2c_xfer(bus, &msg, 1);
}

static int ingenic_i2c_probe(struct udevice *bus)
{
	struct ingenic_i2c_priv *priv = dev_get_priv(bus);
	int ret;

	priv->base = dev_remap_addr(bus);
	if (!priv->base)
		return -EINVAL;

	ret = clk_get_by_index(bus, 0, &priv->clk);
	if (ret)
		return ret;

	return clk_enable(&priv->clk);
}

static const struct dm_i2c_ops ingenic_i2c_ops = {
	.xfer = ingenic_i2c_xfer,
	.probe_chip = ingenic_i2c_probe_chip,
	.set_bus_speed = ingenic_i2c_set_bus_speed,
};

static const struct udevice_id ingenic_i2c_ids[] = {
	{ .compatible = "ingenic,x1000-i2c" },
	{ }
};

U_BOOT_DRIVER(ingenic_i2c) = {
	.name = "ingenic_i2c",
	.id = UCLASS_I2C,
	.of_match = ingenic_i2c_ids,
	.probe = ingenic_i2c_probe,
	.priv_auto = sizeof(struct ingenic_i2c_priv),
	.ops = &ingenic_i2c_ops,
};
