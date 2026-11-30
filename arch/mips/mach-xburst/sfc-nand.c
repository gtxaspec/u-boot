// SPDX-License-Identifier: GPL-2.0+
/*
 * Minimal SPI NAND reader for the SFC of the Ingenic T23 and T31, for the
 * stages that run before driver model: the TPL uses it to fetch the SPL, and
 * the SPL's NAND loader (common/spl/spl_nand.c) to fetch what it boots.
 *
 * It reads pages with the chip's own ECC, one line wide, by polling, and
 * skips blocks that carry a bad-block marker.
 */

#include <nand.h>
#include <asm/io.h>
#include <asm/unaligned.h>
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/types.h>
#include <mach/t31-sfc.h>

/* The same block at the same address on both SoCs */
#define SFC_BASE		0xb3440000

#define GLB_TRAN_DIR		BIT(13)
#define TRAN_REQ		BIT(3)
#define CLR_TREQ		BIT(3)

#define SPINAND_RESET		0xff
#define SPINAND_READ_ID		0x9f
#define SPINAND_GET_FEATURE	0x0f
#define SPINAND_SET_FEATURE	0x1f
#define SPINAND_PAGE_READ	0x13
#define SPINAND_READ_CACHE	0x03

#define SPINAND_REG_CFG		0xb0
#define SPINAND_CFG_ECC_EN	BIT(4)
#define SPINAND_CFG_BUF_READ	BIT(3)	/* Winbond: one page per PAGE READ */
#define SPINAND_REG_STATUS	0xc0
#define SPINAND_STATUS_BUSY	BIT(0)

#define SPINAND_PAGE_SIZE	2048
#define SPINAND_PAGES_PER_BLOCK	64

/**
 * struct sfc_nand_chip - what differs between the SPI NAND parts
 * @mfr: manufacturer ID
 * @dev: device ID
 * @ecc_shift: position of the ECC field in the status register
 * @ecc_mask: mask of that field, once shifted down
 * @ecc_fail: value of the field after an uncorrectable read
 * @plane_select: the column carries the plane bit of the page (Micron)
 */
struct sfc_nand_chip {
	u8 mfr;
	u8 dev;
	u8 ecc_shift;
	u8 ecc_mask;
	u8 ecc_fail;
	bool plane_select;
};

/*
 * Most parts report ECC in two bits at [5:4], where 2 is uncorrectable: an
 * unlisted part is read that way. Only the exceptions need a line here.
 */
static const struct sfc_nand_chip sfc_nand_chips[] = {
	{ 0x2c, 0x24, 4, 0x7, 0x2, true },	/* Micron MT29F2G01ABAGD */
	{ 0xc8, 0xb1, 4, 0x7, 0x7 },		/* GigaDevice GD5F1GQ4UC */
	{ 0xc8, 0xb2, 4, 0x7, 0x7 },		/* GigaDevice GD5F2GQ4UC */
};

static const struct sfc_nand_chip sfc_nand_default = { 0, 0, 4, 0x3, 0x2 };

static const struct sfc_nand_chip *chip;

static u32 sfc_readl(u32 reg)
{
	return readl((void __iomem *)(SFC_BASE + reg));
}

static void sfc_writel(u32 val, u32 reg)
{
	writel(val, (void __iomem *)(SFC_BASE + reg));
}

static void sfc_wait_end(void)
{
	while (!(sfc_readl(SFC_SR) & SFC_SR_END))
		;
	sfc_writel(CLR_END, SFC_SCR);
}

/* Start a single-phase transfer: command, address, dummy bits, data */
static void sfc_start(u8 cmd, u32 addr, u32 addr_len, u32 dummy_bits, u32 len,
		      bool out)
{
	u32 glb = sfc_readl(SFC_GLB);

	glb &= ~(PHASE_NUM_MSK | GLB_TRAN_DIR);
	glb |= 1 << PHASE_NUM_OFFSET;
	if (out)
		glb |= GLB_TRAN_DIR;
	sfc_writel(glb, SFC_GLB);

	sfc_writel(STOP, SFC_TRIG);
	sfc_writel(FLUSH, SFC_TRIG);
	sfc_writel(len, SFC_TRAN_LEN);
	sfc_writel(addr_len << ADDR_WIDTH_OFFSET | CMD_EN |
		   dummy_bits << DMYBITS_OFFSET | (len ? DATEEN : 0) | cmd,
		   SFC_TRAN_CONF(0));
	sfc_writel(addr, SFC_DEV_ADDR(0));
	sfc_writel(0, SFC_DEV_ADDR_PLUS(0));
	sfc_writel(START, SFC_TRIG);
}

/* The FIFO delivers whole words; @buf may be unaligned and of any length */
static void sfc_read(void *buf, u32 len)
{
	u32 words = DIV_ROUND_UP(len, 4);
	u32 n, word;

	while (words) {
		if (!(sfc_readl(SFC_SR) & RECE_REQ))
			continue;
		sfc_writel(CLR_RREQ, SFC_SCR);
		for (n = min_t(u32, words, THRESHOLD); n; n--, words--) {
			word = sfc_readl(SFC_DR);
			if (len >= 4) {
				put_unaligned(word, (u32 *)buf);
				buf += 4;
				len -= 4;
			} else {
				memcpy(buf, &word, len);
				len = 0;
			}
		}
	}
	sfc_wait_end();
}

static u8 spinand_get_feature(u8 reg)
{
	u32 val = 0;

	sfc_start(SPINAND_GET_FEATURE, reg, 1, 0, 1, false);
	sfc_read(&val, 1);

	return val;
}

static void spinand_set_feature(u8 reg, u8 val)
{
	sfc_start(SPINAND_SET_FEATURE, reg, 1, 0, 1, true);
	while (!(sfc_readl(SFC_SR) & TRAN_REQ))
		;
	sfc_writel(CLR_TREQ, SFC_SCR);
	sfc_writel(val, SFC_DR);
	sfc_wait_end();
}

/* Some parts answer READ ID after a dummy byte, others after an address byte */
static void spinand_identify(void)
{
	static const u8 form[][2] = { { 0, 8 }, { 1, 0 } };
	u8 id[4];
	int i, j;

	chip = &sfc_nand_default;
	for (i = 0; i < ARRAY_SIZE(form); i++) {
		sfc_start(SPINAND_READ_ID, 0, form[i][0], form[i][1], 4, false);
		sfc_read(id, 4);
		for (j = 0; j < ARRAY_SIZE(sfc_nand_chips); j++) {
			if ((id[0] == sfc_nand_chips[j].mfr &&
			     id[1] == sfc_nand_chips[j].dev) ||
			    (id[1] == sfc_nand_chips[j].mfr &&
			     id[2] == sfc_nand_chips[j].dev)) {
				chip = &sfc_nand_chips[j];
				return;
			}
		}
	}
}

/*
 * Read part of a page.
 * Return: 0, 1 if the page opens a block that is marked bad, -EIO on an
 * uncorrectable read
 */
static int spinand_read_page(u32 page, u32 column, void *dst, u32 len)
{
	u32 plane = 0;
	u8 status, marker;

	sfc_start(SPINAND_PAGE_READ, page, 3, 0, 0, false);
	sfc_wait_end();
	do {
		status = spinand_get_feature(SPINAND_REG_STATUS);
	} while (status & SPINAND_STATUS_BUSY);

	if (((status >> chip->ecc_shift) & chip->ecc_mask) == chip->ecc_fail)
		return -EIO;

	if (chip->plane_select)
		plane = ((page / SPINAND_PAGES_PER_BLOCK) & 1) << 12;

	if (!(page % SPINAND_PAGES_PER_BLOCK)) {
		sfc_start(SPINAND_READ_CACHE, plane | SPINAND_PAGE_SIZE, 2, 8,
			  1, false);
		sfc_read(&marker, 1);
		if (marker != 0xff)
			return 1;
	}

	sfc_start(SPINAND_READ_CACHE, plane | column, 2, 8, len, false);
	sfc_read(dst, len);

	return 0;
}

void nand_init(void)
{
	if (chip)
		return;

	sfc_writel(CLR_END | CLR_TREQ | CLR_RREQ | BIT(1) | BIT(0), SFC_SCR);
	sfc_start(SPINAND_RESET, 0, 0, 0, 0, false);
	sfc_wait_end();
	udelay(500);

	spinand_identify();
	spinand_set_feature(SPINAND_REG_CFG,
			    spinand_get_feature(SPINAND_REG_CFG) |
			    SPINAND_CFG_ECC_EN | SPINAND_CFG_BUF_READ);
}

void nand_deselect(void)
{
}

unsigned int nand_page_size(void)
{
	return SPINAND_PAGE_SIZE;
}

int nand_spl_load_image(u32 offs, unsigned int size, void *dst)
{
	u32 page, column, len;
	int ret;

	while (size) {
		page = offs / SPINAND_PAGE_SIZE;
		column = offs % SPINAND_PAGE_SIZE;
		len = min_t(u32, SPINAND_PAGE_SIZE - column, size);

		ret = spinand_read_page(page, column, dst, len);
		if (ret < 0)
			return ret;
		if (ret) {
			offs += SPINAND_PAGES_PER_BLOCK * SPINAND_PAGE_SIZE;
			continue;
		}

		dst += len;
		offs += len;
		size -= len;
	}

	return 0;
}
