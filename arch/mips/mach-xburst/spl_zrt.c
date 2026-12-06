// SPDX-License-Identifier: GPL-2.0+
/*
 * Ingenic Zeratul: boot the tag's system straight from SPL.
 *
 * Any failure returns an error, which makes SPL go on to load U-Boot.
 */

#include <image.h>
#include <malloc.h>
#include <mapmem.h>
#include <spl.h>
#include <asm/io.h>
#include <asm/mipsregs.h>
#include <gzip.h>
#include <linux/lzo.h>
#include <lzma/LzmaTools.h>
#include <mach/lzma.h>
#include <mach/zrt.h>

/*
 * The CPM scratch register outlives a reset. The running system stores a
 * request there for the next boot to stop in U-Boot, and the loader answers.
 */
#define CPM_CPSPR		((void __iomem *)0xb0000034)
#define CPM_CPSPPR		((void __iomem *)0xb0000038)
#define CPSPPR_UNLOCK		0x5a5a
#define CPSPR_BOOT_UBOOT	0x1a1a
#define CPSPR_BOOT_UBOOT_ACK	0x3535

#define ZRT_MAX_ARGS		256

static char **zrt_argv;
static int zrt_argc;
static bool zrt_want_uboot;

int spl_start_uboot(void)
{
	if (readl(CPM_CPSPR) == CPSPR_BOOT_UBOOT) {
		writel(CPSPPR_UNLOCK, CPM_CPSPPR);
		writel(CPSPR_BOOT_UBOOT_ACK, CPM_CPSPR);
		writel(0, CPM_CPSPPR);
		zrt_want_uboot = true;
	}

	return zrt_want_uboot;
}

__weak void xburst_zrt_spl_init(void)
{
}

__weak bool xburst_zrt_flash_slower(void)
{
	return false;
}

__weak void xburst_zrt_prepare_for_linux(void)
{
}

void spl_board_prepare_for_linux(void)
{
	xburst_zrt_prepare_for_linux();
	zrt_fast_start_handover();
}

void spl_mips_linux_legacy_args(int *argc, char ***argv)
{
	*argc = zrt_argc;
	*argv = zrt_argv;
}

/* Split in place at blanks outside double quotes; argv[0] stays empty */
static int zrt_split_args(char *args)
{
	bool quoted = false;

	zrt_argv = calloc(ZRT_MAX_ARGS, sizeof(*zrt_argv));
	if (!zrt_argv)
		return -ENOMEM;

	zrt_argc = 1;
	while (*args && zrt_argc < ZRT_MAX_ARGS) {
		while (*args == ' ')
			args++;
		if (!*args)
			break;
		zrt_argv[zrt_argc++] = args;
		for (; *args && (quoted || *args != ' '); args++) {
			if (*args == '"')
				quoted = !quoted;
		}
		if (*args)
			*args++ = '\0';
	}

	return 0;
}

/*
 * The T30 SPL runs with a write-through KSEG0 (see t30/soc.c). Copying
 * out of the SFC FIFO, the CRC and the unpack then run at ~7 MB/s,
 * whatever the flash delivers. With XBURST_ZRT_UNPACK_WRITEBACK they run
 * write-back, and zrt_writeback_end() writes back and invalidates L1 and
 * L2 whole before going back to write-through, on success and on error.
 */
static u32 zrt_writeback_begin(void)
{
	u32 c0;

	if (!IS_ENABLED(CONFIG_XBURST_ZRT_UNPACK_WRITEBACK))
		return 0;
	c0 = read_c0_config();
	write_c0_config((c0 & ~CONF_CM_CMASK) | CONF_CM_CACHABLE_NONCOHERENT);
	__asm__ __volatile__("ehb");
	return c0;
}

static void zrt_writeback_end(u32 c0)
{
	if (!IS_ENABLED(CONFIG_XBURST_ZRT_UNPACK_WRITEBACK))
		return;
	xburst_flush_cache_all();
	write_c0_config(c0);
	__asm__ __volatile__("ehb");
}

/* unpack (or copy) a uImage payload to dst; *out: room in, size out */
static int zrt_unpack_kernel_data(struct legacy_img_hdr *hdr, void *dst,
				  size_t len, size_t *out)
{
	void *src = hdr + 1;
	int ret;

	if (zrt_kernel_is_jzlzma(hdr)) {
		ret = xburst_lzma_decompress(src, len, dst, out);
	} else if (image_get_comp(hdr) == IH_COMP_LZO) {
		ret = lzop_decompress(src, len, dst, out);
	} else if (CONFIG_IS_ENABLED(LZMA) &&
		   image_get_comp(hdr) == IH_COMP_LZMA) {
		SizeT lz_out = *out;

		ret = lzmaBuffToBuffDecompress(dst, &lz_out, src, len);
		*out = lz_out;
	} else if (CONFIG_IS_ENABLED(GZIP) &&
		   image_get_comp(hdr) == IH_COMP_GZIP) {
		unsigned long gz_len = len;

		ret = gunzip(dst, *out, src, &gz_len);
		*out = gz_len;
	} else if (image_get_comp(hdr) == IH_COMP_NONE) {
		memmove(dst, src, len);
		*out = len;
		ret = 0;
	} else {
		ret = -ENOSYS;
	}
	return ret;
}

static int zrt_unpack_kernel(struct legacy_img_hdr *hdr,
			     struct spl_image_info *spl_image)
{
	ulong load = image_get_load(hdr);
	size_t len = image_get_data_size(hdr);
	void *dst = map_sysmem(load, 0);
	size_t out = CONFIG_XBURST_ZRT_RAMDISK_ADDR - load;
	int ret;

	if (!image_check_os(hdr, IH_OS_LINUX))
		return -EINVAL;

	ret = zrt_unpack_kernel_data(hdr, dst, len, &out);
	if (ret)
		return ret == -ENOSYS ? ret : -EIO;

	spl_image->name = "Linux";
	spl_image->os = IH_OS_LINUX;
	spl_image->load_addr = load;
	spl_image->entry_point = image_get_ep(hdr);
	spl_image->size = out;

	return 0;
}

/*
 * kernel uImage: read, check the header and the data CRC, unpack. The size
 * in the header is checked against the tag before the read; a bad read of
 * the load address or the entry point only shows in the header CRC.
 */
static int zrt_load_kernel_checked(const struct zrt_image *kernel,
				   struct spl_image_info *spl_image)
{
	struct legacy_img_hdr *hdr;
	int ret;

	ret = zrt_load_kernel(kernel, &hdr);
	if (ret)
		return ret;
	if (!image_check_hcrc(hdr) || !image_check_dcrc(hdr))
		return -EBADMSG;

	return zrt_unpack_kernel(hdr, spl_image);
}

static int zrt_boot_slot(struct spl_image_info *spl_image,
			 const struct zrt_tag *tag, int slot)
{
	const struct zrt_image *kernel = slot ? &tag->kernel2 : &tag->kernel;
	const struct zrt_image *rootfs = slot ? &tag->rootfs2 : &tag->rootfs;
	size_t packed = 0, unpacked = 0;
	char *args;
	u32 c0;
	int ret;

	if (!kernel->size)
		return -ENOENT;

	/*
	 * "rootfs=0@0": the root file system stays on flash (root= in the
	 * command line) and there is no ramdisk to load. A second slot
	 * needs its own ramdisk.
	 */
	if (rootfs->size) {
		c0 = zrt_writeback_begin();
		ret = zrt_load_rootfs(rootfs, &packed, &unpacked);
		zrt_writeback_end(c0);
		if (ret)
			return ret;
	} else if (slot) {
		return -ENOENT;
	}
	c0 = zrt_writeback_begin();
	ret = zrt_load_kernel_checked(kernel, spl_image);
	zrt_writeback_end(c0);
	if (ret)
		return ret;

	/* The kernel reads its arguments from here, so they are not freed */
	args = zrt_bootargs(tag, slot, packed, unpacked);
	if (!args)
		return -ENOMEM;

	return zrt_split_args(args);
}

/*
 * Whether an error may come from a bad flash read, which a slower or
 * narrower read can fix: a read error or timeout, a bad checksum, or a bad
 * magic or size (-EINVAL, what a garbled header looks like). A missing
 * image, a compression the SPL cannot unpack, no memory and so on are not.
 */
static bool zrt_read_error(int err)
{
	switch (err) {
	case 0:
	case -ENOENT:
	case -ENOSYS:
	case -ENOMEM:
	case -EPROTONOSUPPORT:
	case -ECANCELED:
		return false;
	default:
		return true;
	}
}

/*
 * After a read error: go to a slower but safer way of reading the flash.
 * Return: true when there was one to go to
 */
static bool zrt_flash_fallback(int err)
{
	return zrt_read_error(err) &&
	       (zrt_flash_single_lane() || xburst_zrt_flash_slower());
}

/* the tag (~96 KiB) is read, checked and copied with the write-back cache too */
static int zrt_read_tag_wb(struct zrt_tag *tag)
{
	u32 c0 = zrt_writeback_begin();
	int ret = zrt_read_tag(tag);

	zrt_writeback_end(c0);
	return ret;
}

static int spl_zrt_load_image(struct spl_image_info *spl_image,
			      struct spl_boot_device *bootdev)
{
	struct zrt_tag tag;
	int ret;

	if (spl_start_uboot())
		return -ECANCELED;

	xburst_zrt_spl_init();
	/* each fallback step (one line, then the slower clock) is taken once */
	ret = zrt_read_tag_wb(&tag);
	while (zrt_flash_fallback(ret))
		ret = zrt_read_tag_wb(&tag);
	if (!ret) {
		zrt_fast_start(&tag);
		ret = zrt_boot_slot(spl_image, &tag, 0);
		while (zrt_flash_fallback(ret))
			ret = zrt_boot_slot(spl_image, &tag, 0);
		if (ret)
			ret = zrt_boot_slot(spl_image, &tag, 1);
	}
	/* Keeps the generic SPI loader off its own falcon path */
	if (ret)
		zrt_want_uboot = true;

	return ret;
}

/* Ahead of the generic loader of whichever flash the board boots from */
SPL_LOAD_IMAGE_METHOD("Zeratul tag", 0, BOOT_DEVICE_SPI, spl_zrt_load_image);
SPL_LOAD_IMAGE_METHOD("Zeratul tag", 0, BOOT_DEVICE_NAND, spl_zrt_load_image);
