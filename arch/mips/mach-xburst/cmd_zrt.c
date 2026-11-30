// SPDX-License-Identifier: GPL-2.0+
/*
 * "zrt" command: boot the system an Ingenic Zeratul tag partition describes.
 *
 * The tag names a kernel and a root filesystem on the SPI NOR and carries the
 * kernel command line. The kernel is a legacy uImage. The root filesystem is
 * a compressed cpio archive (lzop, or JZLZMA where the SoC has the engine)
 * that the loader, not the kernel, unpacks and passes as rd_start/rd_size.
 */

#include <command.h>
#include <dm.h>
#include <env.h>
#include <image.h>
#include <malloc.h>
#include <mapmem.h>
#include <spi_flash.h>
#include <u-boot/crc.h>
#include <vsprintf.h>
#include <asm/unaligned.h>
#include <linux/lzo.h>
#include <linux/sizes.h>
#include <mach/lzma.h>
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

/*
 * JZLZMA root filesystems come in the vendor's mark_rootfs wrapper: unpacked
 * size, packed size, then the legacy image magic.
 */
struct zrt_jz_rootfs {
	__le32 unpacked;
	__le32 packed;
	__le32 magic;
};

static int zrt_load_jz_rootfs(struct udevice *flash, const struct zrt_image *img,
			      size_t *packed, size_t *unpacked)
{
	struct zrt_jz_rootfs *hdr = map_sysmem(CONFIG_XBURST_ZRT_ROOTFS_STAGE_ADDR,
					       img->size);
	void *dst = map_sysmem(CONFIG_XBURST_ZRT_RAMDISK_ADDR, 0);
	int ret;

	if (!IS_ENABLED(CONFIG_XBURST_LZMA))
		return -ENOSYS;

	*packed = le32_to_cpu(hdr->packed);
	if (*packed > img->size - sizeof(*hdr))
		return -EINVAL;
	ret = spi_flash_read_dm(flash, img->offset + sizeof(*hdr), *packed, hdr);
	if (ret)
		return ret;

	return xburst_lzma_decompress(hdr, *packed, dst, unpacked);
}

/* Unpack the root filesystem of one slot; gives its packed and unpacked sizes */
static int zrt_load_rootfs(struct udevice *flash, const struct zrt_image *img,
			   size_t *packed, size_t *unpacked)
{
	u8 *src = map_sysmem(CONFIG_XBURST_ZRT_ROOTFS_STAGE_ADDR, img->size);
	u8 *dst = map_sysmem(CONFIG_XBURST_ZRT_RAMDISK_ADDR, 0);
	struct zrt_jz_rootfs *jz = (void *)src;
	size_t len = img->size;
	u32 mark;
	int ret;

	ret = spi_flash_read_dm(flash, img->offset, sizeof(*jz), src);
	if (ret)
		return ret;
	if (le32_to_cpu(jz->magic) == IH_MAGIC)
		return zrt_load_jz_rootfs(flash, img, packed, unpacked);

	/*
	 * The vendor's mark_rootfs tool replaces the first magic word of an
	 * lzop archive with its length, so only that much needs reading.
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

/*
 * Vendor uImages mark a JZLZMA kernel with the compression ID that mainline
 * gives to LZ4. Unpack such a kernel in place at its load address and put an
 * "uncompressed" header in front of it for bootm.
 */
static int zrt_unpack_jz_kernel(struct legacy_img_hdr *stage, ulong *addrp)
{
	ulong load = image_get_load(stage);
	struct legacy_img_hdr *hdr = map_sysmem(load - sizeof(*hdr), 0);
	void *dst = map_sysmem(load, 0);
	size_t len;
	int ret;

	ret = xburst_lzma_decompress(stage + 1, image_get_data_size(stage), dst,
				     &len);
	if (ret)
		return ret;

	memcpy(hdr, stage, sizeof(*hdr));
	image_set_comp(hdr, IH_COMP_NONE);
	image_set_size(hdr, len);
	image_set_dcrc(hdr, crc32(0, dst, len));
	image_set_hcrc(hdr, 0);
	image_set_hcrc(hdr, crc32(0, (u8 *)hdr, sizeof(*hdr)));
	*addrp = load - sizeof(*hdr);

	return 0;
}

static int zrt_load_kernel(struct udevice *flash, const struct zrt_image *img,
			   ulong *addrp)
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

	ret = spi_flash_read_dm(flash, img->offset + sizeof(*hdr), len, hdr + 1);
	if (ret)
		return ret;

	*addrp = CONFIG_XBURST_ZRT_KERNEL_STAGE_ADDR;
	if (IS_ENABLED(CONFIG_XBURST_LZMA) &&
	    image_get_comp(hdr) == IH_COMP_LZ4 &&
	    get_unaligned_le32(hdr + 1) != LZ4F_MAGIC)
		return zrt_unpack_jz_kernel(hdr, addrp);

	return 0;
}

static int zrt_boot_slot(struct udevice *flash, const struct zrt_tag *tag,
			 int slot)
{
	const struct zrt_image *kernel = slot ? &tag->kernel2 : &tag->kernel;
	const struct zrt_image *rootfs = slot ? &tag->rootfs2 : &tag->rootfs;
	size_t packed, unpacked;
	ulong addr;
	char *args;
	int len, ret;

	if (!kernel->size || !rootfs->size)
		return -ENOENT;

	ret = zrt_load_rootfs(flash, rootfs, &packed, &unpacked);
	if (ret) {
		printf("zrt: rootfs error: %d\n", ret);
		return ret;
	}
	ret = zrt_load_kernel(flash, kernel, &addr);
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

	return run_commandf("bootm %lx", addr);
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
