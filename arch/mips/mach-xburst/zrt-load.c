// SPDX-License-Identifier: GPL-2.0+
/*
 * Ingenic Zeratul: load what a tag names from the SPI NOR.
 *
 * The kernel is a legacy uImage. The root filesystem is a compressed cpio
 * archive (lzop, or JZLZMA where the SoC has the engine) that the loader, not
 * the kernel, unpacks and passes as rd_start/rd_size.
 */

#include <dm.h>
#include <image.h>
#include <malloc.h>
#include <mapmem.h>
#include <spi_flash.h>
#include <vsprintf.h>
#include <asm/unaligned.h>
#include <linux/lzo.h>
#include <linux/sizes.h>
#include <mach/lzma.h>
#include <mach/zrt.h>

static const u8 lzop_magic[] = { 0x89, 'L', 'Z', 'O' };

int zrt_read_tag(struct udevice **flashp, void **bufp,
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

int zrt_load_rootfs(struct udevice *flash, const struct zrt_image *img,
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

int zrt_load_kernel(struct udevice *flash, const struct zrt_image *img,
		    struct legacy_img_hdr **hdrp)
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
	*hdrp = hdr;

	return spi_flash_read_dm(flash, img->offset + sizeof(*hdr), len, hdr + 1);
}

bool zrt_kernel_is_jzlzma(const struct legacy_img_hdr *hdr)
{
	return IS_ENABLED(CONFIG_XBURST_LZMA) &&
	       image_get_comp(hdr) == IH_COMP_LZ4 &&
	       get_unaligned_le32(hdr + 1) != LZ4F_MAGIC;
}

char *zrt_bootargs(const struct zrt_tag *tag, int slot, size_t packed,
		   size_t unpacked)
{
	char *args;
	int len;

	args = malloc(strlen(tag->cmdline) + strlen(tag->env) + 160);
	if (!args)
		return NULL;

	/*
	 * No RISC-V firmware or sensor settings are started here, which the
	 * kernel's ISP driver must be told (riscv_fw, sensor_setting_fw).
	 */
	len = sprintf(args, "%s %s lzo_size=%u rd_start=0x%x rd_size=0x%x%s",
		      tag->cmdline, tag->env, (uint)packed,
		      CONFIG_XBURST_ZRT_RAMDISK_ADDR, (uint)unpacked,
		      slot ? " os2_flag=1" : "");
	sprintf(args + len, " tagbk=%u riscv_fw=-1 sensor_setting_fw=-1",
		tag->backup);

	return args;
}
