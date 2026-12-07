// SPDX-License-Identifier: GPL-2.0+
/*
 * Tests for the Ingenic Zeratul tag parser. All start with 'zrt_tag'
 */

#include <malloc.h>
#include <zrt_tag.h>
#include <u-boot/crc.h>
#include <asm/unaligned.h>
#include <linux/sizes.h>
#include <linux/string.h>
#include <test/ut.h>
#include "bootstd_common.h"

#define CMDLINE		"console=ttyS1,115200n8 mem=64M@0x0 root=/dev/ram0"
#define ENV		"senv;[HW];init_vw=1920;eenv;"
#define BOOTINFO	"kernel=5M@0x98000 rootfs=3072K@0x598000"

static void put_segment(void *tag, u32 offs, u32 magic, const char *str)
{
	put_unaligned_le32(magic, tag + offs);
	if (str)
		strcpy(tag + offs + 4, str);
}

/* An erased flash with a head, an end marker and the segments a boot needs */
static void *make_tag(u32 area)
{
	void *tag = malloc(ZRT_TAG_AREA_MAX);

	if (!tag)
		return NULL;
	memset(tag, 0xff, ZRT_TAG_AREA_MAX);
	put_unaligned_le32(ZRT_TAG_HEAD, tag);
	put_unaligned_le32(ZRT_TAG_END, tag + area - 4);
	put_segment(tag, 0x1000, ZRT_SEG_SENSOR, NULL);
	put_segment(tag, 0x2000, ZRT_SEG_CMDLINE, CMDLINE);
	put_segment(tag, 0x3000, ZRT_SEG_ENV, ENV);
	put_segment(tag, 0x4000, ZRT_SEG_BOOTINFO, BOOTINFO);
	put_segment(tag, 0x6000, ZRT_SEG_AE_TABLE, NULL);
	if (area > SZ_64K) {
		put_segment(tag, 0x5000, ZRT_SEG_SENSOR1, NULL);
		put_segment(tag, 0x7000, ZRT_SEG_AE_TABLE1, NULL);
	}
	if (area > SZ_64K + SZ_16K) {
		put_segment(tag, 0x8000, ZRT_SEG_SENSOR2, NULL);
		put_segment(tag, 0x9000, ZRT_SEG_AE_TABLE2, NULL);
	}

	return tag;
}

/* A complete single-sensor tag */
static int zrt_tag_basic(struct unit_test_state *uts)
{
	void *buf = make_tag(SZ_64K);
	struct zrt_tag tag;

	ut_assertnonnull(buf);
	ut_assertok(zrt_tag_parse(buf, ZRT_TAG_AREA_MAX, &tag));
	ut_asserteq(SZ_64K, tag.area);
	ut_asserteq(0, tag.backup);
	ut_asserteq_str(CMDLINE, tag.cmdline);
	ut_asserteq_str(ENV, tag.env);
	ut_asserteq(5 * SZ_1M, tag.kernel.size);
	ut_asserteq(0x98000, tag.kernel.offset);
	ut_asserteq(3 * SZ_1M, tag.rootfs.size);
	ut_asserteq(0x598000, tag.rootfs.offset);
	ut_asserteq(0, tag.kernel2.size);
	ut_asserteq(0, tag.rootfs2.size);
	ut_asserteq(1, tag.sensors);
	ut_asserteq_ptr(buf + 0x1000, tag.sensor[0]);
	ut_asserteq_ptr(buf + 0x6000, tag.ae_table[0]);
	ut_assertnull(tag.sensor[1]);
	free(buf);

	return 0;
}
BOOTSTD_TEST(zrt_tag_basic, 0);

/* Segments missing from the first half are taken from the second */
static int zrt_tag_backup(struct unit_test_state *uts)
{
	void *buf = make_tag(SZ_64K);
	struct zrt_tag tag;

	ut_assertnonnull(buf);
	memset(buf + 0x2000, 0xff, 0x2000);
	put_segment(buf, 0x9000, ZRT_SEG_CMDLINE, "backup " CMDLINE);
	put_segment(buf, 0xa000, ZRT_SEG_ENV, ENV);
	put_unaligned_le32(0, buf);

	ut_assertok(zrt_tag_parse(buf, ZRT_TAG_AREA_MAX, &tag));
	ut_asserteq(ZRT_BACKUP_HEAD | ZRT_BACKUP_CMDLINE | ZRT_BACKUP_ENV,
		    tag.backup);
	ut_asserteq_str("backup " CMDLINE, tag.cmdline);
	ut_asserteq_str(ENV, tag.env);
	free(buf);

	return 0;
}
BOOTSTD_TEST(zrt_tag_backup, 0);

/* Two- and three-sensor tags have a larger segment area */
static int zrt_tag_area(struct unit_test_state *uts)
{
	static const u32 areas[] = { 0x14000, 0x18000 };
	struct zrt_tag tag;
	void *buf;
	int i;

	for (i = 0; i < ARRAY_SIZE(areas); i++) {
		buf = make_tag(areas[i]);
		ut_assertnonnull(buf);
		ut_assertok(zrt_tag_parse(buf, ZRT_TAG_AREA_MAX, &tag));
		ut_asserteq(areas[i], tag.area);
		ut_asserteq(i + 2, tag.sensors);
		ut_asserteq_ptr(buf + 0x5000, tag.sensor[1]);
		ut_asserteq_ptr(buf + 0x7000, tag.ae_table[1]);
		if (i) {
			ut_asserteq_ptr(buf + 0x8000, tag.sensor[2]);
			ut_asserteq_ptr(buf + 0x9000, tag.ae_table[2]);
		}

		/* Every further sensor has to be described */
		memset(buf + 0x7000, 0xff, ZRT_TAG_SEGMENT);
		ut_asserteq(-ENOENT,
			    zrt_tag_parse(buf, ZRT_TAG_AREA_MAX, &tag));
		free(buf);
	}

	return 0;
}
BOOTSTD_TEST(zrt_tag_area, 0);

/* Both slots, and a second slot that is only half described */
static int zrt_tag_slots(struct unit_test_state *uts)
{
	void *buf = make_tag(SZ_64K);
	struct zrt_tag tag;

	ut_assertnonnull(buf);
	put_segment(buf, 0x4000, ZRT_SEG_BOOTINFO,
		    BOOTINFO " kernel2=2656K@0x7D0000 rootfs2=4M@0xA68000");
	ut_assertok(zrt_tag_parse(buf, ZRT_TAG_AREA_MAX, &tag));
	ut_asserteq(2656 * SZ_1K, tag.kernel2.size);
	ut_asserteq(0x7d0000, tag.kernel2.offset);
	ut_asserteq(4 * SZ_1M, tag.rootfs2.size);
	ut_asserteq(0xa68000, tag.rootfs2.offset);

	put_segment(buf, 0x4000, ZRT_SEG_BOOTINFO,
		    BOOTINFO " kernel2=2656K@0x7D0000");
	ut_assertok(zrt_tag_parse(buf, ZRT_TAG_AREA_MAX, &tag));
	ut_asserteq(0, tag.kernel2.size);
	ut_asserteq(0, tag.rootfs2.size);
	free(buf);

	return 0;
}
BOOTSTD_TEST(zrt_tag_slots, 0);

/* Strings that run into erased flash, and an env behind a checksum word */
static int zrt_tag_strings(struct unit_test_state *uts)
{
	void *buf = make_tag(SZ_64K);
	struct zrt_tag tag;

	ut_assertnonnull(buf);
	memcpy(buf + 0x2004, CMDLINE, strlen(CMDLINE));
	memset(buf + 0x2004 + strlen(CMDLINE), 0xff, 16);
	put_unaligned_le32(0x8e10fe2c, buf + 0x3004);
	strcpy(buf + 0x3008, ENV);

	ut_assertok(zrt_tag_parse(buf, ZRT_TAG_AREA_MAX, &tag));
	ut_asserteq_str(CMDLINE, tag.cmdline);
	ut_asserteq_str(ENV, tag.env);
	free(buf);

	return 0;
}
BOOTSTD_TEST(zrt_tag_strings, 0);

/* Tags the loader must refuse */
static int zrt_tag_bad(struct unit_test_state *uts)
{
	struct zrt_tag tag;
	void *buf;

	buf = make_tag(SZ_64K);
	ut_assertnonnull(buf);
	ut_asserteq(-EINVAL, zrt_tag_parse(buf, SZ_32K, &tag));
	put_unaligned_le32(0, buf + SZ_64K - 4);
	ut_asserteq(-EINVAL, zrt_tag_parse(buf, ZRT_TAG_AREA_MAX, &tag));
	free(buf);

	buf = make_tag(SZ_64K);
	ut_assertnonnull(buf);
	memset(buf + 0x2000, 0xff, 4);
	ut_asserteq(-ENOENT, zrt_tag_parse(buf, ZRT_TAG_AREA_MAX, &tag));
	free(buf);

	buf = make_tag(SZ_64K);
	ut_assertnonnull(buf);
	put_segment(buf, 0x4000, ZRT_SEG_BOOTINFO, "kernel=5M@0x98000");
	ut_asserteq(-ENOENT, zrt_tag_parse(buf, ZRT_TAG_AREA_MAX, &tag));
	put_segment(buf, 0x4000, ZRT_SEG_BOOTINFO, "kernel=5M rootfs=3M@0");
	ut_asserteq(-EINVAL, zrt_tag_parse(buf, ZRT_TAG_AREA_MAX, &tag));
	free(buf);

	return 0;
}
BOOTSTD_TEST(zrt_tag_bad, 0);

/* A CRC segment, with a backup copy, and a tag that does not match it */
static int zrt_tag_crc(struct unit_test_state *uts)
{
	/* zlib.crc32() of make_tag(SZ_64K) without the slots 0x5000, 0xd000 */
	const u32 crc = 0x45b8aa62;
	struct zrt_tag tag;
	void *buf;

	if (!IS_ENABLED(CONFIG_ZRT_TAG_CRC))
		return -EAGAIN;

	buf = make_tag(SZ_64K);
	ut_assertnonnull(buf);
	ut_assertok(zrt_tag_parse(buf, ZRT_TAG_AREA_MAX, &tag));

	put_unaligned_le32(ZRT_SEG_CRC, buf + 0x5000);
	put_unaligned_le32(crc, buf + 0x5004);
	put_unaligned_le32(ZRT_SEG_CRC, buf + 0xd000);
	put_unaligned_le32(crc, buf + 0xd004);
	ut_assertok(zrt_tag_parse(buf, ZRT_TAG_AREA_MAX, &tag));
	free(buf);

	/* A bit flipped in an erased slot */
	buf = make_tag(SZ_64K);
	ut_assertnonnull(buf);
	put_unaligned_le32(ZRT_SEG_CRC, buf + 0x5000);
	put_unaligned_le32(crc, buf + 0x5004);
	*(u8 *)(buf + 0x7123) ^= 0x10;
	ut_asserteq(-EBADMSG, zrt_tag_parse(buf, ZRT_TAG_AREA_MAX, &tag));
	free(buf);

	return 0;
}
BOOTSTD_TEST(zrt_tag_crc, 0);

#define INFO_BOOTINFO	"SFC0:kernel=4M@0xc0000 rootfs=2M@0x4c0000 " \
			"kernel2=4M@0x6c0000 rootfs2=2M@0xac0000;" \
			"SFC1:kernel=1M@0x0"
#define INFO_SENS_STEP	0x300
/* Day and night tables of 2 and 1 entries: 0x100 + 3 * 8 bytes */
#define INFO_ATAB_STEP	0x118

static void put_info_header(void *hdr, u32 cameras)
{
	memset(hdr, 0, ZRT_INFO_SIZE);
	put_unaligned_le32(ZRT_TAG_HEAD, hdr);
	put_unaligned_le32(1, hdr + ZRT_INFO_VERSION);
	put_unaligned_le32(0x1000, hdr + ZRT_INFO_SENSOR_SIZE);
	put_unaligned_le32(0x1000, hdr + ZRT_INFO_AE_TABLE_SIZE);
	put_unaligned_le32(0x1000, hdr + ZRT_INFO_SENSOR);
	put_unaligned_le32(0x2000, hdr + ZRT_INFO_CMDLINE);
	put_unaligned_le32(0x3000, hdr + ZRT_INFO_BOOTINFO);
	put_unaligned_le32(0x4000, hdr + ZRT_INFO_AE_TABLE);
	put_unaligned_le32(0x7000, hdr + ZRT_INFO_ENV);
	put_unaligned_le32(0x10000, hdr + ZRT_INFO_IQ);
	put_unaligned_le32(0x32000, hdr + ZRT_INFO_IQ + 4);
	put_unaligned_le32(1, hdr + ZRT_INFO_IQ + 8);
	put_unaligned_le32(0x42000, hdr + ZRT_INFO_RISCV);
	put_unaligned_le32(0x2c800, hdr + ZRT_INFO_RISCV + 4);
	put_unaligned_le32(1, hdr + ZRT_INFO_RISCV + 8);
	put_unaligned_le32(1, hdr + ZRT_INFO_RISCV + 12);
	put_unaligned_le32(cameras, hdr + ZRT_INFO_CAMERAS);
	*(u8 *)(hdr + ZRT_INFO_MASK_BOOT) = 1;
	put_unaligned_le32(crc32(0, hdr, ZRT_INFO_SIZE), hdr + ZRT_INFO_CRC);
}

/* A tag_info tag with two sensors, its backup half a copy of the primary */
static void *make_info_tag(void)
{
	void *tag = malloc(ZRT_TAG_AREA_MAX);
	int i;

	if (!tag)
		return NULL;
	memset(tag, 0xff, ZRT_TAG_AREA_MAX);
	put_info_header(tag, 2);
	put_segment(tag, 0x2000, ZRT_SEG_CMDLINE, CMDLINE);
	put_segment(tag, 0x3000, ZRT_SEG_BOOTINFO, INFO_BOOTINFO);
	put_segment(tag, 0x7000, ZRT_SEG_ENV, ENV);
	for (i = 0; i < 2; i++) {
		void *sens = tag + 0x1000 + i * INFO_SENS_STEP;
		void *atab = tag + 0x4000 + i * INFO_ATAB_STEP;

		put_unaligned_le32(ZRT_SEG_SENSOR, sens);
		put_unaligned_le32(INFO_SENS_STEP, sens + ZRT_INFO_SENS_STEP);
		put_unaligned_le32(ZRT_SEG_AE_TABLE, atab);
		put_unaligned_le32(2, atab + ZRT_INFO_ATAB_LENS);
		put_unaligned_le32(1, atab + ZRT_INFO_ATAB_LENS + 4);
		put_unaligned_le32(0, atab + ZRT_INFO_ATAB_LENS + 8);
		put_unaligned_le32(0, atab + ZRT_INFO_ATAB_LENS + 12);
	}
	put_unaligned_le32(ZRT_TAG_END, tag + ZRT_INFO_HALF - 4);
	memcpy(tag + ZRT_INFO_HALF, tag, ZRT_INFO_HALF);

	return tag;
}

/* The T32/T33 layout: offsets from the header, sensors chained */
static int zrt_tag_info_basic(struct unit_test_state *uts)
{
	struct zrt_tag tag;
	void *buf;

	if (!IS_ENABLED(CONFIG_ZRT_TAG_INFO))
		return -EAGAIN;

	buf = make_info_tag();
	ut_assertnonnull(buf);
	ut_assertok(zrt_tag_parse(buf, ZRT_TAG_AREA_MAX, &tag));
	ut_asserteq(ZRT_LAYOUT_INFO, tag.layout);
	ut_asserteq(SZ_64K, tag.area);
	ut_asserteq(0, tag.backup);
	ut_asserteq_str(CMDLINE, tag.cmdline);
	ut_asserteq_str(ENV, tag.env);
	/* the boot flash's section only */
	ut_asserteq(4 * SZ_1M, tag.kernel.size);
	ut_asserteq(0xc0000, tag.kernel.offset);
	ut_asserteq(2 * SZ_1M, tag.rootfs.size);
	ut_asserteq(0x4c0000, tag.rootfs.offset);
	ut_asserteq(0x6c0000, tag.kernel2.offset);
	ut_asserteq(0xac0000, tag.rootfs2.offset);
	ut_asserteq(2, tag.sensors);
	ut_asserteq_ptr(buf + 0x1000, tag.sensor[0]);
	ut_asserteq_ptr(buf + 0x1000 + INFO_SENS_STEP, tag.sensor[1]);
	ut_asserteq_ptr(buf + 0x4000, tag.ae_table[0]);
	ut_asserteq_ptr(buf + 0x4000 + INFO_ATAB_STEP, tag.ae_table[1]);
	ut_assertnull(tag.sensor[2]);
	ut_asserteq(0x10000, tag.iq.offset);
	ut_asserteq(0x32000, tag.iq.size);
	ut_assert(tag.iq.packed);
	ut_asserteq(0x42000, tag.riscv.offset);
	ut_asserteq(0x2c800, tag.riscv.size);
	ut_asserteq(1, tag.riscv.mask);
	ut_assert(tag.mask_boot_funcs);
	free(buf);

	return 0;
}
BOOTSTD_TEST(zrt_tag_info_basic, 0);

/* A broken header, segment or record is taken from the backup half */
static int zrt_tag_info_backup(struct unit_test_state *uts)
{
	struct zrt_tag tag;
	void *buf;

	if (!IS_ENABLED(CONFIG_ZRT_TAG_INFO))
		return -EAGAIN;

	buf = make_info_tag();
	ut_assertnonnull(buf);
	put_unaligned_le32(0, buf + ZRT_INFO_CRC);
	put_unaligned_le32(0, buf + 0x2000);
	put_unaligned_le32(0, buf + 0x4000 + INFO_ATAB_STEP);
	put_segment(buf, ZRT_INFO_HALF + 0x2000, ZRT_SEG_CMDLINE,
		    "backup " CMDLINE);

	ut_assertok(zrt_tag_parse(buf, ZRT_TAG_AREA_MAX, &tag));
	ut_asserteq(ZRT_LAYOUT_INFO, tag.layout);
	ut_asserteq(ZRT_BACKUP_HEAD | ZRT_BACKUP_CMDLINE | ZRT_BACKUP_SENSOR,
		    tag.backup);
	ut_asserteq_str("backup " CMDLINE, tag.cmdline);
	ut_asserteq_ptr(buf + ZRT_INFO_HALF + 0x4000 + INFO_ATAB_STEP,
			tag.ae_table[1]);
	free(buf);

	return 0;
}
BOOTSTD_TEST(zrt_tag_info_backup, 0);

/* Headers that fail their CRC, impossible sensor counts and chains */
static int zrt_tag_info_bad(struct unit_test_state *uts)
{
	struct zrt_tag tag;
	void *buf;

	if (!IS_ENABLED(CONFIG_ZRT_TAG_INFO))
		return -EAGAIN;

	/* without a good header the tag is read in the segment layout */
	buf = make_info_tag();
	ut_assertnonnull(buf);
	put_unaligned_le32(0, buf + ZRT_INFO_CRC);
	put_unaligned_le32(0, buf + ZRT_INFO_HALF + ZRT_INFO_CRC);
	ut_assertok(zrt_tag_parse(buf, ZRT_TAG_AREA_MAX, &tag));
	ut_asserteq(ZRT_LAYOUT_SEGMENTS, tag.layout);
	free(buf);

	buf = make_info_tag();
	ut_assertnonnull(buf);
	put_info_header(buf, ZRT_MAX_SENSORS + 1);
	ut_asserteq(-EINVAL, zrt_tag_parse(buf, ZRT_TAG_AREA_MAX, &tag));
	free(buf);

	buf = make_info_tag();
	ut_assertnonnull(buf);
	put_unaligned_le32(0, buf + 0x1000 + ZRT_INFO_SENS_STEP);
	ut_asserteq(-EINVAL, zrt_tag_parse(buf, ZRT_TAG_AREA_MAX, &tag));
	free(buf);

	return 0;
}
BOOTSTD_TEST(zrt_tag_info_bad, 0);
