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

#include <linux/types.h>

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
};

/**
 * zrt_tag_parse() - parse the segment area of a tag
 * @buf: tag, from its head; strings are terminated in place
 * @len: bytes available at @buf
 * @tag: result; its strings point into @buf
 * Return: 0, -EINVAL on a bad tag, -ENOENT when a needed segment or key is
 *	missing from both copies
 */
int zrt_tag_parse(void *buf, size_t len, struct zrt_tag *tag);

#endif
