/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * Ingenic Zeratul fast-boot "tag" partition.
 *
 * The tag starts with a set of 4 KiB segments, each opened by a four-character
 * magic, written twice: the primary copies follow the head segment, the backup
 * copies fill the second half. It closes with an end marker. The RISC-V
 * firmware and the sensor (IQ) settings follow the segment area.
 */

#ifndef __MACH_XBURST_ZRT_H
#define __MACH_XBURST_ZRT_H

#include <linux/errno.h>
#include <linux/types.h>

struct legacy_img_hdr;
struct udevice;

#define ZRT_TAG_HEAD		0xa108c309
#define ZRT_TAG_END		0x55aacc33
#define ZRT_TAG_SEGMENT		0x1000
/* Segment area: 64 KiB with one sensor, 80 with two, 96 with three */
#define ZRT_TAG_AREA_MIN	0x10000
#define ZRT_TAG_AREA_MAX	0x18000

#define ZRT_SEG_SENSOR		0x534e4553	/* "SENS" */
#define ZRT_SEG_CMDLINE		0x4c444d43	/* "CMDL" */
#define ZRT_SEG_ENV		0x49564e45	/* "ENVI" */
#define ZRT_SEG_BOOTINFO	0x46495442	/* "BTIF" */
#define ZRT_SEG_AE_TABLE	0x42415441	/* "ATAB" */

/* Bits of zrt_tag.backup: the segment was taken from its backup copy */
#define ZRT_BACKUP_HEAD		BIT(0)
#define ZRT_BACKUP_CMDLINE	BIT(1)
#define ZRT_BACKUP_ENV		BIT(2)
#define ZRT_BACKUP_SENSOR	BIT(3)
#define ZRT_BACKUP_BOOTINFO	BIT(4)

/**
 * struct zrt_image - one flash extent named by the boot info segment
 * @offset: flash offset
 * @size: partition size
 */
struct zrt_image {
	u32 offset;
	u32 size;
};

/**
 * struct zrt_tag - what the loader needs from a tag
 * @area: size of the segment area
 * @cmdline: kernel command line
 * @env: vendor environment string ("senv;...;eenv;"), appended to the
 *	command line
 * @kernel: kernel and rootfs of the first slot
 * @rootfs: see @kernel
 * @kernel2: second slot; sizes are zero when the tag has none
 * @rootfs2: see @kernel2
 * @backup: ZRT_BACKUP_* bits
 * @sensor: sensor init segment, NULL when missing
 * @ae_table: start exposure table segment, NULL when missing
 * @riscv_fw: -1 when the RISC-V firmware was unusable or not looked at
 * @sensor_setting_fw: 0 when the sensor settings were good, else -1
 * @sensor_i2c_error: -1 when the loader failed to program the sensor
 */
struct zrt_tag {
	u32 area;
	const char *cmdline;
	const char *env;
	struct zrt_image kernel;
	struct zrt_image rootfs;
	struct zrt_image kernel2;
	struct zrt_image rootfs2;
	u32 backup;
	const void *sensor;
	const void *ae_table;
	int riscv_fw;
	int sensor_setting_fw;
	int sensor_i2c_error;
};

/**
 * zrt_tag_parse() - parse the segment area of a tag
 * @buf: tag, from its head; strings are terminated in place
 * @len: bytes available at @buf
 * @tag: result; its pointers point into @buf
 * Return: 0, -EINVAL on a bad tag, -ENOENT when a needed segment or key is
 *	missing from both copies
 */
int zrt_tag_parse(void *buf, size_t len, struct zrt_tag *tag);

/**
 * zrt_read_tag() - read the tag from the SPI NOR and parse it
 * @flashp: set to the flash device
 * @tag: result; its pointers point into the copy of the tag kept at
 *	CONFIG_XBURST_ZRT_TAG_ADDR, where the kernel looks for it too
 * Return: 0 or a negative error
 */
int zrt_read_tag(struct udevice **flashp, struct zrt_tag *tag);

/**
 * zrt_fast_start() - power the sensor and start the RISC-V firmware
 * @flash: flash device
 * @tag: parsed tag; the fast-start flags are set
 *
 * A failure is not fatal: the kernel then brings the sensor up by itself.
 *
 * Return: 0 when the sensor was handed over or programmed, or a negative error
 */
#if CONFIG_IS_ENABLED(XBURST_ZRT_FAST_START)
int zrt_fast_start(struct udevice *flash, struct zrt_tag *tag);
#else
static inline int zrt_fast_start(struct udevice *flash, struct zrt_tag *tag)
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
 * @flash: flash device
 * @img: its extent
 * @packed: set to the archive's size in flash
 * @unpacked: set to its size at CONFIG_XBURST_ZRT_RAMDISK_ADDR
 * Return: 0 or a negative error
 */
int zrt_load_rootfs(struct udevice *flash, const struct zrt_image *img,
		    size_t *packed, size_t *unpacked);

/**
 * zrt_load_kernel() - read a kernel uImage, as it is in flash
 * @flash: flash device
 * @img: its extent
 * @hdrp: set to the image, at CONFIG_XBURST_ZRT_KERNEL_STAGE_ADDR
 * Return: 0 or a negative error
 */
int zrt_load_kernel(struct udevice *flash, const struct zrt_image *img,
		    struct legacy_img_hdr **hdrp);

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

#endif
