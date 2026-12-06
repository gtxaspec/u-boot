// SPDX-License-Identifier: GPL-2.0+
/*
 * Ingenic Zeratul fast-boot tag parser.
 */

#include <errno.h>
#include <log.h>
#include <vsprintf.h>
#include <zrt_tag.h>
#include <u-boot/crc.h>
#include <asm/unaligned.h>
#include <linux/kernel.h>
#include <linux/sizes.h>
#include <linux/string.h>

/* Segment area sizes the vendor tag generator can produce */
static const u32 zrt_areas[] = { 0x10000, 0x14000, 0x18000 };

static const u32 zrt_sensor_magic[ZRT_MAX_SENSORS] = {
	ZRT_SEG_SENSOR, ZRT_SEG_SENSOR1, ZRT_SEG_SENSOR2,
};

static const u32 zrt_ae_table_magic[ZRT_MAX_SENSORS] = {
	ZRT_SEG_AE_TABLE, ZRT_SEG_AE_TABLE1, ZRT_SEG_AE_TABLE2,
};

/*
 * Segments are found by magic, not by offset: the offsets move with the number
 * of sensors. The first hit is the primary copy, the second the backup.
 */
static char *zrt_segment(void *buf, u32 area, u32 magic, bool *backup)
{
	char *found = NULL;
	u32 offs;

	*backup = false;
	for (offs = ZRT_TAG_SEGMENT; offs < area; offs += ZRT_TAG_SEGMENT) {
		if (get_unaligned_le32(buf + offs) != magic)
			continue;
		if (offs >= area / 2)
			*backup = true;
		found = buf + offs + 4;
		break;
	}

	return found;
}

/* Strings are NUL terminated, or run into the segment's 0xff erase padding */
static void zrt_terminate(char *str)
{
	char *end = str + ZRT_TAG_SEGMENT - 4 - 1;

	while (str < end && *str && (u8)*str != 0xff)
		str++;
	*str = '\0';
}

/* "<key>SIZE@OFFSET", sizes with the usual K/M/G suffixes */
static int zrt_extent(const char *info, const char *key, struct zrt_image *img)
{
	const char *p = strstr(info, key);
	char *end;

	if (!p)
		return -ENOENT;

	img->size = ustrtoul(p + strlen(key), &end, 0);
	if (*end != '@')
		return -EINVAL;
	img->offset = ustrtoul(end + 1, &end, 0);

	return 0;
}

/*
 * The CRC-32 of the first TCRC segment, over the segment area with every
 * TCRC segment left out, so that a backup copy of it may be there too.
 * Return: 0 when it matches or there is none, else -EBADMSG
 */
static int zrt_check_crc(const void *buf, u32 area)
{
	u32 crc = 0, want = 0, offs;
	bool found = false;

	for (offs = 0; offs < area; offs += ZRT_TAG_SEGMENT) {
		if (offs && get_unaligned_le32(buf + offs) == ZRT_SEG_CRC) {
			if (!found)
				want = get_unaligned_le32(buf + offs + 4);
			found = true;
			continue;
		}
		crc = crc32(crc, buf + offs, ZRT_TAG_SEGMENT);
	}
	if (found && crc != want) {
		log_debug("zrt: tag CRC %08x, expected %08x\n", crc, want);
		return -EBADMSG;
	}

	return 0;
}

int zrt_tag_parse(void *buf, size_t len, struct zrt_tag *tag)
{
	char *info, *seg;
	bool backup;
	int i, ret;

	memset(tag, 0, sizeof(*tag));

	if (len < ZRT_TAG_AREA_MIN)
		return -EINVAL;
	/* The loader survives a bad head as long as the end marker is there */
	if (get_unaligned_le32(buf) != ZRT_TAG_HEAD)
		tag->backup |= ZRT_BACKUP_HEAD;

	for (i = 0; i < ARRAY_SIZE(zrt_areas); i++) {
		if (len >= zrt_areas[i] &&
		    get_unaligned_le32(buf + zrt_areas[i] - 4) == ZRT_TAG_END) {
			tag->area = zrt_areas[i];
			tag->sensors = i + 1;
			break;
		}
	}
	if (!tag->area) {
		log_debug("zrt: no tag end marker\n");
		return -EINVAL;
	}
	if (CONFIG_IS_ENABLED(ZRT_TAG_CRC)) {
		ret = zrt_check_crc(buf, tag->area);
		if (ret)
			return ret;
	}

	tag->cmdline = zrt_segment(buf, tag->area, ZRT_SEG_CMDLINE, &backup);
	if (!tag->cmdline)
		return -ENOENT;
	if (backup)
		tag->backup |= ZRT_BACKUP_CMDLINE;
	zrt_terminate((char *)tag->cmdline);

	tag->env = zrt_segment(buf, tag->area, ZRT_SEG_ENV, &backup);
	if (!tag->env)
		return -ENOENT;
	if (backup)
		tag->backup |= ZRT_BACKUP_ENV;
	zrt_terminate((char *)tag->env);
	/* Some products put a checksum word in front of the string */
	if (strncmp(tag->env, "senv", 4) && !strncmp(tag->env + 4, "senv", 4))
		tag->env += 4;

	/*
	 * A tag may come without the first sensor's segments: it then boots
	 * without the fast start. Further sensors have to be described.
	 */
	for (i = 0; i < tag->sensors; i++) {
		seg = zrt_segment(buf, tag->area, zrt_sensor_magic[i], &backup);
		if (seg) {
			tag->sensor[i] = seg - 4;
			if (backup)
				tag->backup |= ZRT_BACKUP_SENSOR;
		} else if (i) {
			return -ENOENT;
		}

		seg = zrt_segment(buf, tag->area, zrt_ae_table_magic[i],
				  &backup);
		if (seg)
			tag->ae_table[i] = seg - 4;
		else if (i)
			return -ENOENT;
	}
	tag->riscv_fw = -1;
	tag->sensor_setting_fw = -1;

	info = zrt_segment(buf, tag->area, ZRT_SEG_BOOTINFO, &backup);
	if (!info)
		return -ENOENT;
	if (backup)
		tag->backup |= ZRT_BACKUP_BOOTINFO;
	zrt_terminate(info);

	ret = zrt_extent(info, "kernel=", &tag->kernel);
	if (ret)
		return ret;
	ret = zrt_extent(info, "rootfs=", &tag->rootfs);
	if (ret)
		return ret;
	/* The second slot is optional, and only usable as a pair */
	if (zrt_extent(info, "kernel2=", &tag->kernel2) ||
	    zrt_extent(info, "rootfs2=", &tag->rootfs2)) {
		memset(&tag->kernel2, 0, sizeof(tag->kernel2));
		memset(&tag->rootfs2, 0, sizeof(tag->rootfs2));
	}

	return 0;
}
