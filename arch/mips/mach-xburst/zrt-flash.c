// SPDX-License-Identifier: GPL-2.0+
/*
 * Ingenic Zeratul: reading the boot flash, whichever kind the board has.
 *
 * SPI NOR goes through the SPI flash driver. SPI NAND goes through MTD in
 * U-Boot proper and through the SPL NAND reader in SPL; either way a block
 * that is marked bad is skipped and the data continues in the next one, which
 * is how the images are written.
 */

#include <dm.h>
#include <mtd.h>
#include <nand.h>
#include <spi_flash.h>
#include <linux/kernel.h>
#include <linux/mtd/mtd.h>
#include <linux/mtd/spi-nor.h>
#include <mach/zrt.h>

static int zrt_mtd_read(struct mtd_info *mtd, u32 offs, size_t len, void *buf)
{
	size_t chunk, done;
	u32 in_block;
	int ret;

	while (len) {
		in_block = offs & (mtd->erasesize - 1);
		if (mtd_block_isbad(mtd, offs - in_block)) {
			offs += mtd->erasesize;
			continue;
		}

		chunk = min_t(size_t, len, mtd->erasesize - in_block);
		ret = mtd_read(mtd, offs, chunk, &done, buf);
		if (ret && !mtd_is_bitflip(ret))
			return ret;

		buf += chunk;
		offs += chunk;
		len -= chunk;
	}

	return 0;
}

/**
 * zrt_flash_single_lane() - back to Fast Read on one data line
 *
 * Switches the probed spi_nor directly: the SPL cannot remove and re-probe
 * a device (no SPL_DM_DEVICE_REMOVE).
 * Return: true when the read mode was changed
 */
bool zrt_flash_single_lane(void)
{
	struct udevice *dev;
	struct spi_nor *nor;

	/* an SPL on SPI NAND reads with sfc-nand.c, not through spi-nor */
	if (IS_ENABLED(CONFIG_XPL_BUILD) &&
	    IS_ENABLED(CONFIG_SPL_XBURST1_SFC_NAND_BOOT))
		return false;
	if (uclass_first_device_err(UCLASS_SPI_FLASH, &dev))
		return false;
	nor = dev_get_uclass_priv(dev);
	if (nor->read_proto == SNOR_PROTO_1_1_1)
		return false;
	nor->read_opcode = SPINOR_OP_READ_FAST;
	nor->read_proto = SNOR_PROTO_1_1_1;
	nor->read_dummy = 8;
	return true;
}

/*
 * Once, before the first read: the same bytes read on all data lines and
 * on one must match, otherwise the extra lines are not usable (not wired,
 * wrong controller setup) and the loader stays on one line.
 */
static void zrt_flash_lane_check(struct udevice *dev, u32 offs)
{
	struct spi_nor *nor = dev_get_uclass_priv(dev);
	u8 opcode = nor->read_opcode, dummy = nor->read_dummy;
	enum spi_nor_protocol proto = nor->read_proto;
	u8 a[64], b[64];
	static bool done;

	if (done || proto == SNOR_PROTO_1_1_1)
		return;
	done = true;
	if (spi_flash_read_dm(dev, offs, sizeof(a), a))
		goto single;
	zrt_flash_single_lane();
	if (spi_flash_read_dm(dev, offs, sizeof(b), b) || memcmp(a, b, sizeof(a)))
		goto single;
	nor->read_opcode = opcode;
	nor->read_proto = proto;
	nor->read_dummy = dummy;
	return;
single:
	zrt_flash_single_lane();
}

int zrt_flash_read(u32 offs, size_t len, void *buf)
{
	struct mtd_info *mtd;
	struct udevice *dev;
	int ret;

	if (IS_ENABLED(CONFIG_XPL_BUILD) &&
	    IS_ENABLED(CONFIG_SPL_XBURST1_SFC_NAND_BOOT)) {
		nand_init();
		return nand_spl_load_image(offs, len, buf);
	}

	if (!IS_ENABLED(CONFIG_XPL_BUILD) && IS_ENABLED(CONFIG_MTD_SPI_NAND)) {
		mtd_probe_devices();
		mtd = get_mtd_device_nm("spi-nand0");
		if (!IS_ERR(mtd)) {
			ret = zrt_mtd_read(mtd, offs, len, buf);
			put_mtd_device(mtd);
			return ret;
		}
	}

	ret = uclass_first_device_err(UCLASS_SPI_FLASH, &dev);
	if (ret)
		return ret;

	zrt_flash_lane_check(dev, offs);
	return spi_flash_read_dm(dev, offs, len, buf);
}
