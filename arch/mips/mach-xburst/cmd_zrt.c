// SPDX-License-Identifier: GPL-2.0+
/*
 * "zrt" command: boot the system an Ingenic Zeratul tag partition describes.
 *
 * The tag names a kernel and a root filesystem on the SPI NOR and carries the
 * kernel command line. The kernel is a legacy uImage. The root filesystem is
 * an lzop-compressed cpio archive that the loader, not the kernel, unpacks
 * and passes as rd_start/rd_size.
 */

#include <command.h>
#include <dm.h>
#include <env.h>
#include <image.h>
#include <malloc.h>
#include <mapmem.h>
#include <spi_flash.h>
#include <vsprintf.h>
#include <asm/unaligned.h>
#include <linux/lzo.h>
#include <linux/sizes.h>
#include <mach/zrt.h>

static const u8 lzop_magic[] = { 0x89, 'L', 'Z', 'O' };

static int zrt_read_tag(struct udevice **flashp, void **bufp,
			struct zrt_tag *tag)
{
	void *buf;
	int ret;

	ret = uclass_first_device_err(UCLASS_SPI_FLASH, flashp);
	if (ret) {
		printf("zrt: no SPI flash: %d\n", ret);
		return ret;
	}

	buf = malloc(ZRT_TAG_AREA_MAX);
	if (!buf)
		return -ENOMEM;

	ret = spi_flash_read_dm(*flashp, CONFIG_XBURST_ZRT_TAG_OFFSET,
				ZRT_TAG_AREA_MAX, buf);
	if (!ret)
		ret = zrt_tag_parse(buf, ZRT_TAG_AREA_MAX, tag);
	if (ret) {
		printf("zrt: tag error: %d\n", ret);
		free(buf);
		return ret;
	}
	*bufp = buf;

	return 0;
}

/* Unpack the root filesystem of one slot; gives its packed and unpacked sizes */
static int zrt_load_rootfs(struct udevice *flash, const struct zrt_image *img,
			   size_t *packed, size_t *unpacked)
{
	u8 *src = map_sysmem(CONFIG_XBURST_ZRT_ROOTFS_STAGE_ADDR, img->size);
	u8 *dst = map_sysmem(CONFIG_XBURST_ZRT_RAMDISK_ADDR, 0);
	size_t len = img->size;
	u32 mark;
	int ret;

	ret = spi_flash_read_dm(flash, img->offset, sizeof(mark), src);
	if (ret)
		return ret;

	/*
	 * The vendor's mark_rootfs tool replaces the first magic word with the
	 * archive's length, so only that much needs reading.
	 */
	if (memcmp(src, lzop_magic, sizeof(lzop_magic))) {
		mark = ALIGN(get_unaligned_le32(src), SZ_4K);
		if (mark && mark < img->size)
			len = mark;
	}

	ret = spi_flash_read_dm(flash, img->offset, len, src);
	if (ret)
		return ret;
	memcpy(src, lzop_magic, sizeof(lzop_magic));

	*unpacked = CONFIG_XBURST_ZRT_ROOTFS_STAGE_ADDR -
		    CONFIG_XBURST_ZRT_RAMDISK_ADDR;
	ret = lzop_decompress(src, len, dst, unpacked);
	if (ret)
		return -EIO;
	*packed = len;

	return 0;
}

static int zrt_load_kernel(struct udevice *flash, const struct zrt_image *img)
{
	struct legacy_img_hdr *hdr = map_sysmem(CONFIG_XBURST_ZRT_KERNEL_STAGE_ADDR,
						 img->size);
	u32 len;
	int ret;

	ret = spi_flash_read_dm(flash, img->offset, sizeof(*hdr), hdr);
	if (ret)
		return ret;
	if (!image_check_magic(hdr))
		return -EINVAL;

	len = image_get_data_size(hdr);
	if (len > img->size - sizeof(*hdr))
		return -EINVAL;

	return spi_flash_read_dm(flash, img->offset + sizeof(*hdr), len, hdr + 1);
}

static int zrt_boot_slot(struct udevice *flash, const struct zrt_tag *tag,
			 int slot)
{
	const struct zrt_image *kernel = slot ? &tag->kernel2 : &tag->kernel;
	const struct zrt_image *rootfs = slot ? &tag->rootfs2 : &tag->rootfs;
	size_t packed, unpacked;
	char *args;
	int len, ret;

	if (!kernel->size || !rootfs->size)
		return -ENOENT;

	ret = zrt_load_rootfs(flash, rootfs, &packed, &unpacked);
	if (ret) {
		printf("zrt: rootfs error: %d\n", ret);
		return ret;
	}
	ret = zrt_load_kernel(flash, kernel);
	if (ret) {
		printf("zrt: uImage error: %d\n", ret);
		return ret;
	}

	/*
	 * No RISC-V firmware or sensor settings are started from here, which
	 * the kernel's ISP driver must be told (riscv_fw, sensor_setting_fw).
	 */
	args = malloc(strlen(tag->cmdline) + strlen(tag->env) + 160);
	if (!args)
		return -ENOMEM;
	len = sprintf(args, "%s %s lzo_size=%zu rd_start=0x%x rd_size=0x%zx%s",
		      tag->cmdline, tag->env, packed,
		      CONFIG_XBURST_ZRT_RAMDISK_ADDR, unpacked,
		      slot ? " os2_flag=1" : "");
	sprintf(args + len, " tagbk=%u riscv_fw=-1 sensor_setting_fw=-1",
		tag->backup);
	ret = env_set("bootargs", args);
	free(args);
	if (ret)
		return ret;

	return run_commandf("bootm %x", CONFIG_XBURST_ZRT_KERNEL_STAGE_ADDR);
}

static int do_zrt_info(struct cmd_tbl *cmdtp, int flag, int argc,
		       char *const argv[])
{
	struct udevice *flash;
	struct zrt_tag tag;
	void *buf;

	if (zrt_read_tag(&flash, &buf, &tag))
		return CMD_RET_FAILURE;

	printf("area:    %u KiB, backup segments in use: %#x\n",
	       tag.area / SZ_1K, tag.backup);
	printf("cmdline: %s\n", tag.cmdline);
	printf("env:     %s\n", tag.env);
	printf("kernel:  %#x @ %#x\n", tag.kernel.size, tag.kernel.offset);
	printf("rootfs:  %#x @ %#x\n", tag.rootfs.size, tag.rootfs.offset);
	if (tag.kernel2.size) {
		printf("kernel2: %#x @ %#x\n", tag.kernel2.size,
		       tag.kernel2.offset);
		printf("rootfs2: %#x @ %#x\n", tag.rootfs2.size,
		       tag.rootfs2.offset);
	}
	free(buf);

	return CMD_RET_SUCCESS;
}

static int do_zrt_boot(struct cmd_tbl *cmdtp, int flag, int argc,
		       char *const argv[])
{
	struct udevice *flash;
	struct zrt_tag tag;
	void *buf;
	int slot;

	if (zrt_read_tag(&flash, &buf, &tag))
		return CMD_RET_FAILURE;

	if (argc > 1) {
		slot = dectoul(argv[1], NULL);
		if (slot != 1 && slot != 2)
			return CMD_RET_USAGE;
		zrt_boot_slot(flash, &tag, slot - 1);
	} else {
		/* As the vendor loader does: the second slot is the fallback */
		for (slot = 0; slot < 2; slot++)
			zrt_boot_slot(flash, &tag, slot);
	}
	free(buf);

	return CMD_RET_FAILURE;
}

U_BOOT_LONGHELP(zrt,
	"info - show the Zeratul tag\n"
	"zrt boot [1|2] - boot the tag's system (slot 1, then slot 2)");

U_BOOT_CMD_WITH_SUBCMDS(zrt, "Ingenic Zeratul tag boot", zrt_help_text,
	U_BOOT_SUBCMD_MKENT(info, 1, 1, do_zrt_info),
	U_BOOT_SUBCMD_MKENT(boot, 2, 0, do_zrt_boot));
