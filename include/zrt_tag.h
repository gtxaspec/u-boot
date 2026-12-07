/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * Ingenic Zeratul fast-boot "tag" partition.
 *
 * The tag starts with a set of 4 KiB segments, each opened by a four-character
 * magic, written twice: the primary copies follow the head segment, the backup
 * copies fill the second half. It closes with an end marker. The RISC-V
 * firmware and the sensor (IQ) settings follow the segment area.
 *
 * The tags of the T32, T33 and T32 Pro ("tag_info" layout) start with a
 * 256-byte header under a CRC-32 that gives the segments' offsets, chain up
 * to four sensors in one SENS and one ATAB segment, and keep the backup half
 * at a fixed 32 KiB whatever the number of sensors.
 */

#ifndef __ZRT_TAG_H
#define __ZRT_TAG_H

#include <linux/bitops.h>
#include <linux/types.h>

#define ZRT_TAG_HEAD		0xa108c309
#define ZRT_TAG_END		0x55aacc33
#define ZRT_TAG_SEGMENT		0x1000
/* Segment area: 64 KiB with one sensor, 80 with two, 96 with three */
#define ZRT_TAG_AREA_MIN	0x10000
#define ZRT_TAG_AREA_MAX	0x18000

#define ZRT_SEG_SENSOR		0x534e4553	/* "SENS" */
#define ZRT_SEG_SENSOR1		0x314e4553	/* "SEN1" */
#define ZRT_SEG_SENSOR2		0x324e4553	/* "SEN2" */
#define ZRT_SEG_CMDLINE		0x4c444d43	/* "CMDL" */
#define ZRT_SEG_ENV		0x49564e45	/* "ENVI" */
#define ZRT_SEG_BOOTINFO	0x46495442	/* "BTIF" */
#define ZRT_SEG_AE_TABLE	0x42415441	/* "ATAB" */
#define ZRT_SEG_AE_TABLE1	0x31415441	/* "ATA1" */
#define ZRT_SEG_AE_TABLE2	0x32415441	/* "ATA2" */
/* Not from the vendor: CRC-32 of the segment area, TCRC segments left out */
#define ZRT_SEG_CRC		0x43524354	/* "TCRC" */

/* The segment layout has one segment per sensor, for up to three */
#define ZRT_SEG_MAX_SENSORS	3
#define ZRT_MAX_SENSORS		4

/* tag_info layout: the header, and where its fields are */
#define ZRT_INFO_SIZE		0x100
#define ZRT_INFO_HALF		0x8000
#define ZRT_INFO_CRC		0x04
#define ZRT_INFO_VERSION	0x08
#define ZRT_INFO_SENSOR_SIZE	0x14
#define ZRT_INFO_AE_TABLE_SIZE	0x24
#define ZRT_INFO_SENSOR		0x34
#define ZRT_INFO_CMDLINE	0x38
#define ZRT_INFO_BOOTINFO	0x3c
#define ZRT_INFO_AE_TABLE	0x44
#define ZRT_INFO_ENV		0x4c
#define ZRT_INFO_IQ		0x50
#define ZRT_INFO_RISCV		0x64
#define ZRT_INFO_CAMERAS	0x80
#define ZRT_INFO_MASK_BOOT	0x84
/* In a SENS record: the distance to the next sensor's record */
#define ZRT_INFO_SENS_STEP	0x1c
/* In an ATAB record: the four table lengths, in entries of 8 bytes */
#define ZRT_INFO_ATAB_LENS	0x10
#define ZRT_INFO_ATAB_TABLES	0x100

/**
 * enum zrt_tag_layout - how a tag places its segments
 * @ZRT_LAYOUT_SEGMENTS: found by magic; the area grows with the sensors
 * @ZRT_LAYOUT_INFO: at the offsets of the tag_info header
 */
enum zrt_tag_layout {
	ZRT_LAYOUT_SEGMENTS,
	ZRT_LAYOUT_INFO,
};

/**
 * struct zrt_tag_blob - firmware or settings stored after the segment area
 * @offset: offset from the tag's head
 * @size: bytes in the tag
 * @packed: LZMA-packed
 * @mask: bit n set when sensor n has one
 */
struct zrt_tag_blob {
	u32 offset;
	u32 size;
	bool packed;
	u32 mask;
};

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
 * @layout: ZRT_LAYOUT_*
 * @area: size of the segment area
 * @sensors: number of image sensors, which the area size or the tag_info
 *	header tells
 * @cmdline: kernel command line
 * @env: vendor environment string ("senv;...;eenv;"), appended to the
 *	command line
 * @kernel: kernel and rootfs of the first slot
 * @rootfs: see @kernel
 * @kernel2: second slot; sizes are zero when the tag has none
 * @rootfs2: see @kernel2
 * @backup: ZRT_BACKUP_* bits
 * @sensor: sensor init segments; that of the first sensor is NULL when missing
 * @ae_table: start exposure table segments, likewise
 * @iq: sensor settings blobs (tag_info layout only)
 * @riscv: RISC-V firmware blobs (tag_info layout only)
 * @mask_boot_funcs: the tag leaves light sensing, IR-cut and LEDs to the
 *	RISC-V firmware (tag_info layout only)
 * @riscv_fw: -1 when the RISC-V firmware was unusable or not looked at
 * @sensor_setting_fw: 0 when the sensor settings were good, else -1
 * @sensor_i2c_error: -1 when the loader failed to program a sensor
 */
struct zrt_tag {
	enum zrt_tag_layout layout;
	u32 area;
	unsigned int sensors;
	const char *cmdline;
	const char *env;
	struct zrt_image kernel;
	struct zrt_image rootfs;
	struct zrt_image kernel2;
	struct zrt_image rootfs2;
	u32 backup;
	const void *sensor[ZRT_MAX_SENSORS];
	const void *ae_table[ZRT_MAX_SENSORS];
	struct zrt_tag_blob iq;
	struct zrt_tag_blob riscv;
	bool mask_boot_funcs;
	int riscv_fw;
	int sensor_setting_fw;
	int sensor_i2c_error;
};

/**
 * zrt_tag_parse() - parse the segment area of a tag
 * @buf: tag, from its head; strings are terminated in place
 * @len: bytes available at @buf
 * @tag: result; its pointers point into @buf
 * With CONFIG_ZRT_TAG_INFO, a tag whose tag_info header (or its backup) has
 * a good CRC is taken in the tag_info layout, any other in the segment
 * layout; a loader that wants one of them checks @tag->layout.
 *
 * Return: 0, -EINVAL on a bad tag, -ENOENT when a needed segment or key is
 *	missing from both copies, -EBADMSG when the tag has a CRC segment
 *	that does not match (with CONFIG_ZRT_TAG_CRC)
 */
int zrt_tag_parse(void *buf, size_t len, struct zrt_tag *tag);

#endif
