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

	return spi_flash_read_dm(dev, offs, len, buf);
}
