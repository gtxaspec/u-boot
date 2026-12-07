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
 * zrt_flash_fallback() - read the boot flash in a safer way from now on
 *
 * After a read that failed its checks, through the SPI uclass: SPI NOR on
 * two or four data lines is probed again on one (needs DM_DEVICE_REMOVE),
 * then its max_hz is halved from the speed in use. Each step is taken once.
 *
 * Return: true when the next read is narrower or slower
 */
bool zrt_flash_fallback(void);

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
 * zrt_booting_linux() - whether the SPL is about to start Linux
 *
 * True once the SPL framework has prepared the jump to the kernel the
 * Zeratul loader loaded, which it does before spl_board_prepare_for_boot().
 * False on the way to U-Boot proper.
 */
#if CONFIG_IS_ENABLED(XBURST_ZRT)
bool zrt_booting_linux(void);
#else
static inline bool zrt_booting_linux(void)
{
	return false;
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
 * zrt_writeback_begin() - run the cache write-back while the system loads
 *
 * The T30 SPL runs with a write-through cache, which makes reading, checking
 * and unpacking the kernel and the root filesystem CPU bound.
 * zrt_writeback_end() writes the caches back and returns to write-through.
 * Both do nothing without CONFIG_XBURST_ZRT_UNPACK_WRITEBACK.
 */
#if IS_ENABLED(CONFIG_XBURST_ZRT_UNPACK_WRITEBACK)
void zrt_writeback_begin(void);
void zrt_writeback_end(void);
#else
static inline void zrt_writeback_begin(void) {}
static inline void zrt_writeback_end(void) {}
#endif

#endif
