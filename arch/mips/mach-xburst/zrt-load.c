// SPDX-License-Identifier: GPL-2.0+
/*
 * Ingenic Zeratul: load what a tag names from the boot flash.
 *
 * The kernel is a legacy uImage. The root filesystem is a compressed cpio
 * archive (lzop, or JZLZMA where the SoC has the engine) that the loader, not
 * the kernel, unpacks and passes as rd_start/rd_size.
 */

#include <image.h>
#include <malloc.h>
#include <mapmem.h>
#include <vsprintf.h>
#include <asm/unaligned.h>
#include <linux/lzo.h>
#include <linux/sizes.h>
#include <mach/lzma.h>
#include <mach/zrt.h>

static const u8 lzop_magic[] = { 0x89, 'L', 'Z', 'O' };

int zrt_read_tag(struct zrt_tag *tag)
{
	void *buf = map_sysmem(CONFIG_XBURST_ZRT_TAG_ADDR, ZRT_TAG_AREA_MAX);
	int ret;

	ret = zrt_flash_read(CONFIG_XBURST_ZRT_TAG_OFFSET, ZRT_TAG_AREA_MAX,
			     buf);
	if (!ret)
		ret = zrt_tag_parse(buf, ZRT_TAG_AREA_MAX, tag);
	if (ret)
		printf("zrt: tag error: %d\n", ret);

	return ret;
}

/*
 * JZLZMA root filesystems come in the vendor's mark_rootfs wrapper, which
 * puts the legacy image magic after one or two size words.
 */
struct zrt_jz_rootfs {
	__le32 size[2];		/* packed; or unpacked, packed */
	__le32 magic;
};

static int zrt_load_jz_rootfs(const struct zrt_image *img, size_t *packed,
			      size_t *unpacked)
{
	struct zrt_jz_rootfs *hdr = map_sysmem(CONFIG_XBURST_ZRT_ROOTFS_STAGE_ADDR,
					       img->size);
	void *dst = map_sysmem(CONFIG_XBURST_ZRT_RAMDISK_ADDR, 0);
	u32 skip = sizeof(*hdr);
	int ret;

	if (!CONFIG_IS_ENABLED(XBURST_LZMA))
		return -ENOSYS;

	if (le32_to_cpu(hdr->magic) == IH_MAGIC) {
		*packed = le32_to_cpu(hdr->size[1]);
	} else {
		*packed = le32_to_cpu(hdr->size[0]);
		skip -= sizeof(hdr->magic);
	}
	if (*packed > img->size - skip)
		return -EINVAL;
	ret = zrt_flash_read(img->offset + skip, *packed, hdr);
	if (ret)
		return ret;

	return xburst_lzma_decompress(hdr, *packed, dst, unpacked);
}

#define LZOP_F_ADLER32_D	0x00000001
#define LZOP_F_H_FILTER		0x00000800

/* a local copy: lib/zlib/adler32.c comes only with the gzip code */
static u32 zrt_adler32(const u8 *p, size_t n)
{
	u32 a = 1, b = 0;
	size_t k;

	while (n) {
		k = min_t(size_t, n, 5552);	/* no overflow before the modulo */
		n -= k;
		while (k--) {
			a += *p++;
			b += a;
		}
		a %= 65521;
		b %= 65521;
	}
	return (b << 16) | a;
}

/*
 * The lzop block checksums of the unpacked ramdisk (Adler-32 of every
 * block, F_ADLER32_D, which lzop writes by default). lzop_decompress()
 * skips them. The header walk is the one of lzop_decompress(). An archive
 * without F_ADLER32_D (lzop --crc32) passes unchecked.
 */
static int zrt_lzop_check(const u8 *src, size_t len, const u8 *dst)
{
	const u8 *end = src + len;
	u32 dlen, slen, flags;
	u16 version;

	src += 9;			/* magic */
	version = get_unaligned_be16(src);
	src += 7;			/* version, library version, need, method */
	if (version >= 0x0940)
		src++;			/* level */
	flags = get_unaligned_be32(src);
	if (flags & LZOP_F_H_FILTER)
		src += 4;
	src += 12;			/* flags, mode, mtime_low */
	if (version >= 0x0940)
		src += 4;		/* mtime_high */
	src += *src + 1 + 4;		/* name, header checksum */
	if (!(flags & LZOP_F_ADLER32_D))
		return 0;

	/* the end marker is one zero word, which may end the archive */
	while (src + 4 <= end) {
		dlen = get_unaligned_be32(src);
		if (!dlen)
			return 0;
		if (src + 12 > end)
			break;
		slen = get_unaligned_be32(src + 4);
		if (zrt_adler32(dst, dlen) != get_unaligned_be32(src + 8))
			return -EBADMSG;
		src += 12 + slen;
		dst += dlen;
	}
	return -EBADMSG;
}

int zrt_load_rootfs(const struct zrt_image *img, size_t *packed,
		    size_t *unpacked)
{
	u8 *src = map_sysmem(CONFIG_XBURST_ZRT_ROOTFS_STAGE_ADDR, img->size);
	u8 *dst = map_sysmem(CONFIG_XBURST_ZRT_RAMDISK_ADDR, 0);
	struct zrt_jz_rootfs *jz = (void *)src;
	size_t len = img->size;
	u32 mark;
	int ret;

	ret = zrt_flash_read(img->offset, sizeof(*jz), src);
	if (ret)
		return ret;
	if (le32_to_cpu(jz->magic) == IH_MAGIC ||
	    le32_to_cpu(jz->size[1]) == IH_MAGIC)
		return zrt_load_jz_rootfs(img, packed, unpacked);

	/*
	 * The vendor's mark_rootfs tool replaces the first magic word of an
	 * lzop archive with its length, so only that much needs reading.
	 */
	if (memcmp(src, lzop_magic, sizeof(lzop_magic))) {
		mark = ALIGN(get_unaligned_le32(src), SZ_4K);
		if (mark && mark < img->size)
			len = mark;
	}

	ret = zrt_flash_read(img->offset, len, src);
	if (ret)
		return ret;
	memcpy(src, lzop_magic, sizeof(lzop_magic));

	*unpacked = CONFIG_XBURST_ZRT_ROOTFS_STAGE_ADDR -
		    CONFIG_XBURST_ZRT_RAMDISK_ADDR;
	ret = lzop_decompress(src, len, dst, unpacked);
	if (ret)
		return -EIO;
	if (CONFIG_IS_ENABLED(XBURST_ZRT_RAMDISK_CHECK) &&
	    zrt_lzop_check(src, len, dst))
		return -EIO;
	*packed = len;

	return 0;
}

int zrt_load_kernel(const struct zrt_image *img, struct legacy_img_hdr **hdrp)
{
	struct legacy_img_hdr *hdr = map_sysmem(CONFIG_XBURST_ZRT_KERNEL_STAGE_ADDR,
						 img->size);
	u32 len;
	int ret;

	ret = zrt_flash_read(img->offset, sizeof(*hdr), hdr);
	if (ret)
		return ret;
	if (!image_check_magic(hdr))
		return -EINVAL;

	len = image_get_data_size(hdr);
	if (len > img->size - sizeof(*hdr))
		return -EINVAL;
	*hdrp = hdr;

	return zrt_flash_read(img->offset + sizeof(*hdr), len, hdr + 1);
}

bool zrt_kernel_is_jzlzma(const struct legacy_img_hdr *hdr)
{
	return CONFIG_IS_ENABLED(XBURST_LZMA) &&
	       image_get_comp(hdr) == IH_COMP_LZ4 &&
	       get_unaligned_le32(hdr + 1) != LZ4F_MAGIC;
}

char *zrt_bootargs(const struct zrt_tag *tag, int slot, size_t packed,
		   size_t unpacked)
{
	char *args;
	int len;

	args = malloc(strlen(tag->cmdline) + strlen(tag->env) + 192);
	if (!args)
		return NULL;

	len = sprintf(args, "%s %s", tag->cmdline, tag->env);
	if (unpacked) {
		/* The T30's loader leaves the packed size out */
		if (!IS_ENABLED(CONFIG_SOC_T30))
			len += sprintf(args + len, " lzo_size=%u", (uint)packed);
		len += sprintf(args + len, " rd_start=0x%x rd_size=0x%x",
			       CONFIG_XBURST_ZRT_RAMDISK_ADDR, (uint)unpacked);
	}
	if (slot)
		len += sprintf(args + len, " os2_flag=1");
	/*
	 * The kernel's ISP driver takes silence as "the fast start ran". The
	 * T30 has no core to report on.
	 */
	if (!IS_ENABLED(CONFIG_SOC_T30) &&
	    (tag->backup || tag->riscv_fw || tag->sensor_setting_fw))
		len += sprintf(args + len,
			       " tagbk=%u riscv_fw=%d sensor_setting_fw=%d",
			       tag->backup, tag->riscv_fw,
			       tag->sensor_setting_fw);
	if (IS_ENABLED(CONFIG_SOC_T23))
		sprintf(args + len, " sensor_i2c_error=%d",
			tag->sensor_i2c_error);

	return args;
}
