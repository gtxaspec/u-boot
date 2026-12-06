// SPDX-License-Identifier: GPL-2.0+
/*
 * Ingenic SFC (SPI Flash Controller) SPI-MEM driver.
 *
 * Copyright (C) 2024 Ingenic Semiconductor Co.,Ltd.
 * Copyright (C) 2026 Alfonso Gamboa <gtxent@gmail.com>
 *
 * The SFC is a dedicated SPI-NOR controller found on the Ingenic
 * XBurst1 SoCs. The register layout and transfer engine are
 * identical across the T-series (T31/T32/T33/T40/T41); the only
 * per-SoC differences are the controller base address (taken from
 * "reg" in the device tree) and the CGU clock that feeds it
 * (referenced by "clocks"). The SFC speaks the cmd / cmd+data /
 * cmd+addr+data transfer formats and is driven through the SPI-MEM
 * framework.
 *
 * This is a mainline driver-model port of the vendor U-Boot 2022.10
 * driver. The register programming sequence is kept faithful to the
 * vendor implementation; the functional changes are:
 *
 *   1. The controller base address comes from the device tree
 *      ("reg") instead of a compiled-in SoC base.
 *   2. Speeds are those of the flash's clock line, as "spi-max-frequency"
 *      means them. The controller puts half its input clock there
 *      (measured on T20, T21, T23, T30, T31, T32 and T41), so the input
 *      clock is set to twice the speed asked for. The vendor drivers give
 *      the input clock's rate instead: their 50 MHz is 25 MHz here.
 *   3. The first Dual or Quad Output read is checked against a Fast Read
 *      on one data line; when they differ, all reads go out on one line.
 */

#include <clk.h>
#include <dm.h>
#include <errno.h>
#include <spi.h>
#include <spi-mem.h>
#include <asm/io.h>
#include <linux/bitops.h>
#include <linux/err.h>
#include <linux/mtd/spi-nor.h>
#include <linux/string.h>
#include "ingenic_sfc.h"

#ifdef DEBUG
#define sfc_debug(fmt, args...)	printf(fmt, ##args)
#else
#define sfc_debug(fmt, args...)	debug(fmt, ##args)
#endif

/* The flash is clocked at the controller's input clock over this */
#define SFC_CLK_DIV		2

/*
 * The vendor loaders of the first controller generation (T10 to T31) sample
 * half a cycle late, at any speed; those of the later ones do not. A T20
 * that misreads at 61 MHz without the delay reads right with it.
 */
#define SFC_SAMPLE_HALF_CYCLE	1
#define SFC_SMP_DELAY_MSK	0x1f
/*
 * First SFC generation (T30): there is no TRAN_CONF1, the transfer mode
 * (1-1-4 etc.) is TRAN_CONF[31:29] (vendor jz_sfc.h TRAN_MODE_OFFSET 29),
 * and the vendor leaves GLB.WP_EN clear.
 */
#define SFC_TRAN_MODE_CONF0	BIT(8)
/*
 * The T30's vendor kernel samples half a cycle late from an input clock of
 * 100 MHz on, and on time below, as its loaders read. Where the rate is
 * known, the half cycle follows it; a T30N reads corrupt data at 200 MHz
 * without it.
 */
#define SFC_SMP_DELAY_BY_RATE	BIT(9)
#define SFC_SMP_DELAY_MIN_RATE	100000000

static inline u32 sfc_readl(struct sfc_priv *sfc, unsigned int off)
{
	return readl(sfc->base + off);
}

static inline void sfc_writel(struct sfc_priv *sfc, unsigned int off, u32 val)
{
	writel(val, sfc->base + off);
}

static u8 sfc_set_tran_mode(const struct spi_mem_op *op)
{
	u8 cmd_width, addr_width, data_width;

	if (!op)
		return TM_STD_SPI;

	cmd_width = op->cmd.buswidth;
	addr_width = op->addr.buswidth;
	data_width = op->data.buswidth;

	if (cmd_width == 1 && addr_width == 1 && data_width == 1)
		return TM_STD_SPI;	/* 1-1-1 */
	else if (cmd_width == 1 && addr_width == 1 && data_width == 2)
		return TM_DI_DO_SPI;	/* 1-1-2 */
	else if (cmd_width == 1 && addr_width == 2 && data_width == 2)
		return TM_DIO_SPI;	/* 1-2-2 */
	else if (cmd_width == 2 && addr_width == 2 && data_width == 2)
		return TM_FULL_DIO_SPI;	/* 2-2-2 */
	else if (cmd_width == 1 && addr_width == 1 && data_width == 4)
		return TM_QI_QO_SPI;	/* 1-1-4 */
	else if (cmd_width == 1 && addr_width == 4 && data_width == 4)
		return TM_QIO_SPI;	/* 1-4-4 */
	else if (cmd_width == 4 && addr_width == 4 && data_width == 4)
		return TM_FULL_QIO_SPI;	/* 4-4-4 */

	return TM_STD_SPI;
}

static int sfc_write_data(struct sfc_priv *sfc, const void *data, u32 len)
{
	u32 i, timeout = 0xffff;
	u32 tmp_buf[THRESHOLD];
	u32 fifo_num, data_len, fifo_len = THRESHOLD * 4;

	if (!len)
		return 0;

	while (len > 0) {
		if (!(sfc_readl(sfc, SFC_SR) & TRAN_REQ)) {
			if (timeout == 0) {
				printf("SFC: wait TRAN_REQ timeout\n");
				break;
			}
			timeout--;
			continue;
		}
		timeout = 0xffff;

		sfc_writel(sfc, SFC_SCR, CLR_TREQ);
		data_len = (len >= fifo_len) ? fifo_len : len;
		fifo_num = (data_len + 3) / 4;

		memset(tmp_buf, 0, sizeof(tmp_buf));
		memcpy(tmp_buf, data, data_len);
		for (i = 0; i < fifo_num; i++)
			sfc_writel(sfc, SFC_RM_DR, tmp_buf[i]);

		data = (const u8 *)data + data_len;
		len -= data_len;
	}

	return len;
}

static int sfc_read_data(struct sfc_priv *sfc, void *data, u32 len)
{
	u32 i, timeout = 0xffff;
	u32 tmp_buf[THRESHOLD];
	u32 fifo_num, data_len, fifo_len = THRESHOLD * 4;

	if (!len)
		return 0;

	while (len > 0) {
		if (!(sfc_readl(sfc, SFC_SR) & RECE_REQ)) {
			if (timeout == 0) {
				printf("SFC: wait RECE_REQ timeout\n");
				break;
			}
			timeout--;
			continue;
		}
		timeout = 0xffff;

		sfc_writel(sfc, SFC_SCR, CLR_RREQ);
		data_len = (len >= fifo_len) ? fifo_len : len;
		fifo_num = (data_len + 3) / 4;

		for (i = 0; i < fifo_num; i++)
			tmp_buf[i] = sfc_readl(sfc, SFC_RM_DR);
		memcpy(data, tmp_buf, data_len);

		data = (u8 *)data + data_len;
		len -= data_len;
	}

	return len;
}

/*
 * Drive one SPI-MEM operation on the SFC hardware. Supports the
 * cmd / cmd+data / cmd+addr+data transfer formats.
 */
static int sfc_hw_exec_op(struct sfc_priv *sfc, const struct spi_mem_op *op)
{
	u32 timeout = 0xffff;
	u32 left = 0;
	int ret;
	u32 dummy = 0;
	u32 data_dir = 1;
	sfc_reg_t reg = { 0 };

	if (!sfc || !op)
		return -EINVAL;

	sfc_debug("SFC: cmd=0x%02x addr=0x%08llx len=%u dir=%s\n",
		  op->cmd.opcode, (unsigned long long)op->addr.val,
		  op->data.nbytes,
		  op->data.dir == SPI_MEM_DATA_IN ? "in" : "out");

	if (op->dummy.nbytes) {
		dummy = op->dummy.nbytes * 8 / op->dummy.buswidth;
		if (dummy > 32) {
			printf("SFC: dummy bits > 32, not supported\n");
			return -EINVAL;
		}
	}

	if (op->data.nbytes)
		data_dir = (op->data.dir == SPI_MEM_DATA_IN) ? 0 : 1;

	/*
	 * Quiesce the controller before every op. The vendor sfc_read()
	 * issues STOP+FLUSH per transaction; without it a prior transfer
	 * can leave the RX FIFO/state machine wedged so the next op never
	 * sees RECE_REQ.
	 */
	sfc_writel(sfc, SFC_TRIG, TRIG_STOP);
	sfc_writel(sfc, SFC_TRIG, TRIG_FLUSH);
	sfc_writel(sfc, SFC_SCR, CLR_END | CLR_TREQ | CLR_RREQ |
				 CLR_OVER | CLR_UNDER);

	/* SFC_TRAN_LEN is a byte count, not a word count */
	sfc_writel(sfc, SFC_TRAN_LEN, op->data.nbytes);

	reg.b32 = sfc_readl(sfc, SFC_GLB0);
	reg.sfc_glb0.phase_num = 1;
	reg.sfc_glb0.tran_dir = data_dir;
	sfc_writel(sfc, SFC_GLB0, reg.b32);

	reg.b32 = sfc_readl(sfc, SFC_TRAN_CONF0(0));
	reg.sfc_tran_cfg0.addr_width = op->addr.nbytes;
	reg.sfc_tran_cfg0.cmd_en = 1;
	reg.sfc_tran_cfg0.data_en = (op->data.nbytes > 0) ? 1 : 0;
	reg.sfc_tran_cfg0.cmd = op->cmd.opcode;
	reg.sfc_tran_cfg0.dmy_bits = dummy;
	sfc_writel(sfc, SFC_TRAN_CONF0(0), reg.b32);

	if (dev_get_driver_data(sfc->dev) & SFC_TRAN_MODE_CONF0) {
		/* bits 31:29, called clk_mode in the later generations */
		reg.b32 = sfc_readl(sfc, SFC_TRAN_CONF0(0));
		reg.sfc_tran_cfg0.clk_mode = sfc_set_tran_mode(op);
		sfc_writel(sfc, SFC_TRAN_CONF0(0), reg.b32);
	} else {
		reg.b32 = sfc_readl(sfc, SFC_TRAN_CONF1(0));
		reg.sfc_tran_cfg1.tran_md = sfc_set_tran_mode(op);
		sfc_writel(sfc, SFC_TRAN_CONF1(0), reg.b32);
	}

	sfc_writel(sfc, SFC_DEV_ADDR(0), op->addr.val);
	sfc_writel(sfc, SFC_DEV_ADDR_PLUS(0), 0);
	sfc_writel(sfc, SFC_TRIG, TRIG_START);

	/* the FIFO helpers return the bytes left after a timeout */
	if (op->data.dir == SPI_MEM_DATA_OUT)
		left = sfc_write_data(sfc, op->data.buf.out, op->data.nbytes);
	else if (op->data.dir == SPI_MEM_DATA_IN)
		left = sfc_read_data(sfc, op->data.buf.in, op->data.nbytes);
	ret = left ? -ETIMEDOUT : 0;

	timeout = 0xffff;
	while (!(sfc_readl(sfc, SFC_SR) & SR_END)) {
		if (timeout == 0) {
			printf("SFC: wait end timeout\n");
			ret = -ETIMEDOUT;
			break;
		}
		timeout--;
	}

	if (sfc_readl(sfc, SFC_SR) & SR_END)
		sfc_writel(sfc, SFC_SCR, CLR_END);

	return ret;
}

static int sfc_hw_init(struct sfc_priv *sfc)
{
	sfc_reg_t reg = { 0 };
	ulong data = dev_get_driver_data(sfc->dev);
	bool v1 = data & SFC_TRAN_MODE_CONF0;
	u32 i;

	reg.b32 = sfc_readl(sfc, SFC_GLB0);
	reg.sfc_glb0.wp_en = !v1;
	reg.sfc_glb0.tran_dir = 0;
	reg.sfc_glb0.op_mode = 0;
	reg.sfc_glb0.threshold = THRESHOLD;
	sfc_writel(sfc, SFC_GLB0, reg.b32);

	reg.b32 = sfc_readl(sfc, SFC_DEV_CONF);
	reg.sfc_dev_conf.cmd_type = 0;
	reg.sfc_dev_conf.cpol = 0;
	reg.sfc_dev_conf.cpha = 0;
	reg.sfc_dev_conf.smp_delay = data & SFC_SMP_DELAY_MSK;
	reg.sfc_dev_conf.thold = 0;
	reg.sfc_dev_conf.tsetup = 0;
	reg.sfc_dev_conf.tsh = 0;
	reg.sfc_dev_conf.ce_dl = 1;
	reg.sfc_dev_conf.hold_dl = 1;
	reg.sfc_dev_conf.wp_dl = 1;
	sfc_writel(sfc, SFC_DEV_CONF, reg.b32);

	for (i = 0; i < 6; i++) {
		if (v1) {
			/* single lane, FMAT 0; there is no TRAN_CONF1 */
			sfc_writel(sfc, SFC_TRAN_CONF0(i),
				   sfc_readl(sfc, SFC_TRAN_CONF0(i)) &
				   ~(TRAN_CONF0_FMAT | TRAN_CONF0_TRAN_MODE));
			continue;
		}
		sfc_writel(sfc, SFC_TRAN_CONF0(i),
			   sfc_readl(sfc, SFC_TRAN_CONF0(i)) &
			   ~TRAN_CONF0_FMAT);
		sfc_writel(sfc, SFC_TRAN_CONF1(i),
			   sfc_readl(sfc, SFC_TRAN_CONF1(i)) &
			   ~TRAN_CONF1_TRAN_MODE_MSK);
	}

	sfc_writel(sfc, SFC_SCR, CLR_END | CLR_TREQ | CLR_RREQ |
				 CLR_OVER | CLR_UNDER);
	sfc_writel(sfc, SFC_INTC, sfc_readl(sfc, SFC_INTC) |
				  MASK_END | MASK_TREQ | MASK_RREQ |
				  MASK_OVER | MASK_UNDR);
	sfc_writel(sfc, SFC_CGE, 0);

	sfc_writel(sfc, SFC_TRIG, TRIG_STOP);
	sfc_writel(sfc, SFC_TRIG, TRIG_FLUSH);
	sfc_writel(sfc, SFC_TRAN_LEN, 0);

	return 0;
}

/*
 * The Fast Read on one data line that reads what a Dual or Quad Output
 * Fast Read (1-1-2, 1-1-4) reads: the same address and eight dummy cycles.
 * Return: false for any other operation
 */
static bool sfc_one_line_read(const struct spi_mem_op *op,
			      struct spi_mem_op *one)
{
	u8 opcode;

	if (op->data.dir != SPI_MEM_DATA_IN || op->data.buswidth < 2 ||
	    op->cmd.buswidth != 1 || op->addr.buswidth != 1)
		return false;

	switch (op->cmd.opcode) {
	case SPINOR_OP_READ_1_1_2:
	case SPINOR_OP_READ_1_1_4:
		opcode = SPINOR_OP_READ_FAST;
		break;
	case SPINOR_OP_READ_1_1_2_4B:
	case SPINOR_OP_READ_1_1_4_4B:
		opcode = SPINOR_OP_READ_FAST_4B;
		break;
	default:
		return false;
	}

	*one = *op;
	one->cmd.opcode = opcode;
	one->dummy.nbytes = 1;
	one->dummy.buswidth = 1;
	one->data.buswidth = 1;

	return true;
}

/*
 * Once, after the first read of SFC_RX_CHECK_LEN bytes or more on two or
 * four data lines: read its start again on one line. When the two differ,
 * the extra lines do not work (not wired, the flash's QE bit clear, a
 * controller set up wrong), and the read and all that follow go out on one
 * line.
 */
static int sfc_rx_check(struct sfc_priv *sfc, const struct spi_mem_op *op,
			const struct spi_mem_op *one)
{
	struct spi_mem_op check = *one;
	u8 buf[SFC_RX_CHECK_LEN];
	int ret;

	sfc->rx_checked = true;
	check.data.nbytes = sizeof(buf);
	check.data.buf.in = buf;
	ret = sfc_hw_exec_op(sfc, &check);
	if (ret)
		return ret;
	if (!memcmp(buf, op->data.buf.in, sizeof(buf)))
		return 0;

	printf("SFC: reads on %u lines failed, using one\n", op->data.buswidth);
	sfc->rx_one_line = true;

	return sfc_hw_exec_op(sfc, one);
}

/* SPI-MEM entry point */
static int sfc_exec_op(struct spi_slave *slave, const struct spi_mem_op *op)
{
	struct udevice *bus = slave->dev->parent;
	struct sfc_priv *sfc = dev_get_priv(bus);
	struct spi_mem_op one;
	bool wide;
	int ret;

	if (!op->cmd.buswidth || op->cmd.buswidth > 4)
		return -EINVAL;
	if (op->addr.nbytes && (!op->addr.buswidth || op->addr.buswidth > 4))
		return -EINVAL;
	if (op->data.nbytes && (!op->data.buswidth || op->data.buswidth > 4))
		return -EINVAL;

	wide = sfc_one_line_read(op, &one);
	if (wide && sfc->rx_one_line)
		ret = sfc_hw_exec_op(sfc, &one);
	else
		ret = sfc_hw_exec_op(sfc, op);
	if (!ret && wide && !sfc->rx_one_line && !sfc->rx_checked &&
	    op->data.nbytes >= SFC_RX_CHECK_LEN)
		ret = sfc_rx_check(sfc, op, &one);
	if (ret) {
		printf("SFC: operation failed: %d\n", ret);
		return ret;
	}

	return 0;
}

static const struct spi_controller_mem_ops sfc_mem_ops = {
	.exec_op = sfc_exec_op,
};

static int sfc_set_speed(struct udevice *bus, uint speed)
{
	struct sfc_priv *sfc = dev_get_priv(bus);
	ulong rate;

	if (!clk_valid(&sfc->clk))
		return 0;

	if (speed > sfc->max_freq)
		speed = sfc->max_freq;

	/* A clock that cannot be changed runs at what an earlier stage set */
	rate = clk_set_rate(&sfc->clk, (ulong)speed * SFC_CLK_DIV);
	if (IS_ERR_VALUE(rate))
		rate = clk_get_rate(&sfc->clk);

	if (!IS_ERR_VALUE(rate) && rate &&
	    dev_get_driver_data(bus) & SFC_SMP_DELAY_BY_RATE) {
		sfc_reg_t reg;

		reg.b32 = sfc_readl(sfc, SFC_DEV_CONF);
		reg.sfc_dev_conf.smp_delay = rate < SFC_SMP_DELAY_MIN_RATE ?
					     0 : SFC_SAMPLE_HALF_CYCLE;
		sfc_writel(sfc, SFC_DEV_CONF, reg.b32);
	}

	sfc_debug("SFC: %u Hz asked, input clock %lu Hz\n", speed, rate);

	return 0;
}

static int sfc_set_mode(struct udevice *bus, uint mode)
{
	struct sfc_priv *sfc = dev_get_priv(bus);

	sfc->mode = mode;

	/* SFC only supports SPI mode 0 (CPOL=0, CPHA=0) */
	if ((mode & (SPI_CPOL | SPI_CPHA)) != 0)
		return -EINVAL;

	return 0;
}

static int sfc_claim_bus(struct udevice *dev)
{
	return 0;
}

static int sfc_release_bus(struct udevice *dev)
{
	return 0;
}

static int sfc_cs_info(struct udevice *bus, uint cs, struct spi_cs_info *info)
{
	if (cs != SFC_SUPPORTED_CS)
		return -ENODEV;

	info->dev = NULL;
	return 0;
}

static const struct dm_spi_ops sfc_ops = {
	.claim_bus	= sfc_claim_bus,
	.release_bus	= sfc_release_bus,
	.set_speed	= sfc_set_speed,
	.set_mode	= sfc_set_mode,
	.cs_info	= sfc_cs_info,
	.mem_ops	= &sfc_mem_ops,
};

static int sfc_of_to_plat(struct udevice *bus)
{
	struct sfc_priv *sfc = dev_get_priv(bus);
	int ret;

	sfc->base = dev_read_addr_ptr(bus);
	if (!sfc->base)
		return -EINVAL;

	ret = dev_read_u32(bus, "spi-max-frequency", &sfc->max_freq);
	if (ret)
		sfc->max_freq = SFC_DEFAULT_FREQ;

	sfc->mode = 0;
	if (dev_read_bool(bus, "spi-cpol"))
		sfc->mode |= SPI_CPOL;
	if (dev_read_bool(bus, "spi-cpha"))
		sfc->mode |= SPI_CPHA;

	return 0;
}

static int sfc_probe(struct udevice *bus)
{
	struct sfc_priv *sfc = dev_get_priv(bus);
	int ret;

	sfc->dev = bus;

	/*
	 * The SFC pins are muxed by the pin controller (pinctrl-0) and
	 * the functional clock by the CGU clk driver: enable the gate
	 * and program the SSI divider. A USB boot leaves both
	 * unconfigured (a NOR boot does not); without DM clk/pinctrl the
	 * flash probe would read 0xff.
	 */
	ret = clk_get_by_index(bus, 0, &sfc->clk);
	if (!ret)
		clk_enable(&sfc->clk);
	if (!sfc->max_freq)
		sfc->max_freq = SFC_DEFAULT_FREQ;

	ret = sfc_hw_init(sfc);
	if (ret) {
		printf("SFC: hardware init failed: %d\n", ret);
		return ret;
	}

	/* A speed to probe the flash at; the SPI core sets each device's */
	return sfc_set_speed(bus, sfc->max_freq);
}

static const struct udevice_id sfc_ids[] = {
	{ .compatible = "ingenic,a1-sfc" },
	{ .compatible = "ingenic,t30-sfc",
	  .data = SFC_SAMPLE_HALF_CYCLE | SFC_TRAN_MODE_CONF0 |
		  SFC_SMP_DELAY_BY_RATE },
	{ .compatible = "ingenic,t31-sfc", .data = SFC_SAMPLE_HALF_CYCLE },
	{ .compatible = "ingenic,t32-sfc" },
	{ .compatible = "ingenic,t33-sfc" },
	{ .compatible = "ingenic,t40-sfc" },
	{ .compatible = "ingenic,t41-sfc" },
	{ }
};

U_BOOT_DRIVER(ingenic_sfc) = {
	.name		= "ingenic_sfc",
	.id		= UCLASS_SPI,
	.of_match	= sfc_ids,
	.ops		= &sfc_ops,
	.of_to_plat	= sfc_of_to_plat,
	.probe		= sfc_probe,
	.priv_auto	= sizeof(struct sfc_priv),
};
