/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * Ingenic Zeratul: loading and starting what a tag partition describes.
 */

#ifndef __MACH_XBURST_ZRT_H
#define __MACH_XBURST_ZRT_H

#include <zrt_tag.h>
#include <linux/errno.h>
#include <linux/types.h>

struct legacy_img_hdr;

/**
 * zrt_flash_read() - read from the boot flash
 * @offs: flash offset
 * @len: number of bytes
 * @buf: destination
 *
 * On NAND, blocks that are marked bad are skipped.
 *
 * Return: 0 or a negative error
 */
int zrt_flash_read(u32 offs, size_t len, void *buf);

/**
 * zrt_flash_single_lane() - read the SPI NOR flash on one data line again
 *
 * Fallback after a read error with dual or quad reads.
 *
 * Return: true when the read mode was changed
 */
bool zrt_flash_single_lane(void);

/**
 * zrt_read_tag() - read the tag from the boot flash and parse it
 * @tag: result; its pointers point into the copy of the tag kept at
 *	CONFIG_XBURST_ZRT_TAG_ADDR, where the kernel looks for it too
 * Return: 0 or a negative error
 */
int zrt_read_tag(struct zrt_tag *tag);

/**
 * zrt_fast_start() - power the sensor and start the RISC-V firmware
 * @tag: parsed tag; the fast-start flags are set
 *
 * A failure is not fatal: the kernel then brings the sensor up by itself.
 *
 * Return: 0 when the sensor was handed over or programmed, or a negative error
 */
#if CONFIG_IS_ENABLED(XBURST_ZRT_FAST_START)
int zrt_fast_start(struct zrt_tag *tag);
#else
static inline int zrt_fast_start(struct zrt_tag *tag)
{
	return -ENOSYS;
}
#endif

/**
 * zrt_fast_start_handover() - last fast-start step before the kernel runs
 */
#if CONFIG_IS_ENABLED(XBURST_ZRT_FAST_START)
void zrt_fast_start_handover(void);
#else
static inline void zrt_fast_start_handover(void)
{
}
#endif

/**
 * zrt_load_rootfs() - read and unpack a root filesystem
 * @img: its extent
 * @packed: set to the archive's size in flash
 * @unpacked: set to its size at CONFIG_XBURST_ZRT_RAMDISK_ADDR
 * Return: 0 or a negative error
 */
int zrt_load_rootfs(const struct zrt_image *img, size_t *packed,
		    size_t *unpacked);

/**
 * zrt_load_kernel() - read a kernel uImage, as it is in flash
 * @img: its extent
 * @hdrp: set to the image, at CONFIG_XBURST_ZRT_KERNEL_STAGE_ADDR
 * Return: 0 or a negative error
 */
int zrt_load_kernel(const struct zrt_image *img, struct legacy_img_hdr **hdrp);

/**
 * zrt_kernel_is_jzlzma() - tell a JZLZMA kernel from a real LZ4 one
 * @hdr: staged kernel
 *
 * Vendor uImages mark a JZLZMA kernel with the compression ID that mainline
 * gives to LZ4.
 *
 * Return: true when the hardware engine has to unpack it
 */
bool zrt_kernel_is_jzlzma(const struct legacy_img_hdr *hdr);

/**
 * zrt_bootargs() - build the kernel command line for a loaded slot
 * @tag: parsed tag
 * @slot: 0 or 1
 * @packed: from zrt_load_rootfs()
 * @unpacked: from zrt_load_rootfs()
 * Return: allocated string, NULL when out of memory
 */
char *zrt_bootargs(const struct zrt_tag *tag, int slot, size_t packed,
		   size_t unpacked);

/**
 * xburst_zrt_spl_init() - SoC setup before the SPL loader reads the tag
 *
 * Weak, empty by default.
 */
void xburst_zrt_spl_init(void);

/**
 * xburst_zrt_flash_slower() - read the boot flash with a slower clock
 *
 * Fallback after a read error. Weak, returns false by default.
 *
 * Return: true when the clock was lowered
 */
bool xburst_zrt_flash_slower(void);

/**
 * xburst_flush_cache_all() - write back and invalidate L1 D, L2 and L1 I whole
 *
 * Needed by XBURST_ZRT_UNPACK_WRITEBACK, from the SoC (T30: t30/cache.c).
 */
void xburst_flush_cache_all(void);

/**
 * xburst_zrt_prepare_for_linux() - SoC setup right before the jump to Linux
 *
 * What U-Boot proper would have done on the way to the kernel. Weak, empty
 * by default.
 */
void xburst_zrt_prepare_for_linux(void);

#endif
