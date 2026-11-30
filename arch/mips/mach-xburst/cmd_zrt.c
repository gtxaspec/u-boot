// SPDX-License-Identifier: GPL-2.0+
/*
 * "zrt" command: boot the system an Ingenic Zeratul tag partition describes.
 */

#include <command.h>
#include <dm.h>
#include <env.h>
#include <image.h>
#include <malloc.h>
#include <mapmem.h>
#include <vsprintf.h>
#include <linux/sizes.h>
#include <u-boot/crc.h>
#include <mach/lzma.h>
#include <mach/zrt.h>

/*
 * Vendor uImages mark a JZLZMA kernel with the compression ID that mainline
 * gives to LZ4. Unpack such a kernel in place at its load address and put an
 * "uncompressed" header in front of it for bootm.
 */
static int zrt_unpack_jz_kernel(struct legacy_img_hdr *stage, ulong *addrp)
{
	ulong load = image_get_load(stage);
	struct legacy_img_hdr *hdr = map_sysmem(load - sizeof(*hdr), 0);
	void *dst = map_sysmem(load, 0);
	size_t len;
	int ret;

	ret = xburst_lzma_decompress(stage + 1, image_get_data_size(stage), dst,
				     &len);
	if (ret)
		return ret;

	memcpy(hdr, stage, sizeof(*hdr));
	image_set_comp(hdr, IH_COMP_NONE);
	image_set_size(hdr, len);
	image_set_dcrc(hdr, crc32(0, dst, len));
	image_set_hcrc(hdr, 0);
	image_set_hcrc(hdr, crc32(0, (u8 *)hdr, sizeof(*hdr)));
	*addrp = load - sizeof(*hdr);

	return 0;
}

static int zrt_boot_slot(struct udevice *flash, const struct zrt_tag *tag,
			 int slot)
{
	const struct zrt_image *kernel = slot ? &tag->kernel2 : &tag->kernel;
	const struct zrt_image *rootfs = slot ? &tag->rootfs2 : &tag->rootfs;
	struct legacy_img_hdr *hdr;
	size_t packed, unpacked;
	ulong addr;
	char *args;
	int ret;

	if (!kernel->size || !rootfs->size)
		return -ENOENT;

	ret = zrt_load_rootfs(flash, rootfs, &packed, &unpacked);
	if (ret) {
		printf("zrt: rootfs error: %d\n", ret);
		return ret;
	}
	ret = zrt_load_kernel(flash, kernel, &hdr);
	addr = map_to_sysmem(hdr);
	if (!ret && zrt_kernel_is_jzlzma(hdr))
		ret = zrt_unpack_jz_kernel(hdr, &addr);
	if (ret) {
		printf("zrt: uImage error: %d\n", ret);
		return ret;
	}

	args = zrt_bootargs(tag, slot, packed, unpacked);
	if (!args)
		return -ENOMEM;
	ret = env_set("bootargs", args);
	free(args);
	if (ret)
		return ret;

	zrt_fast_start_handover();

	return run_commandf("bootm %lx", addr);
}

static int do_zrt_info(struct cmd_tbl *cmdtp, int flag, int argc,
		       char *const argv[])
{
	struct udevice *flash;
	struct zrt_tag tag;

	if (zrt_read_tag(&flash, &tag))
		return CMD_RET_FAILURE;

	printf("area:    %u KiB, backup segments in use: %#x\n",
	       tag.area / SZ_1K, tag.backup);
	printf("cmdline: %s\n", tag.cmdline);
	printf("env:     %s\n", tag.env);
	printf("kernel:  %#x @ %#x\n", tag.kernel.size, tag.kernel.offset);
	printf("rootfs:  %#x @ %#x\n", tag.rootfs.size, tag.rootfs.offset);
	if (tag.kernel2.size) {
		printf("kernel2: %#x @ %#x\n", tag.kernel2.size,
		       tag.kernel2.offset);
		printf("rootfs2: %#x @ %#x\n", tag.rootfs2.size,
		       tag.rootfs2.offset);
	}

	return CMD_RET_SUCCESS;
}

static int do_zrt_boot(struct cmd_tbl *cmdtp, int flag, int argc,
		       char *const argv[])
{
	struct udevice *flash;
	struct zrt_tag tag;
	int slot;

	if (zrt_read_tag(&flash, &tag))
		return CMD_RET_FAILURE;

	zrt_fast_start(flash, &tag);

	if (argc > 1) {
		slot = dectoul(argv[1], NULL);
		if (slot != 1 && slot != 2)
			return CMD_RET_USAGE;
		zrt_boot_slot(flash, &tag, slot - 1);
	} else {
		/* As the vendor loader does: the second slot is the fallback */
		for (slot = 0; slot < 2; slot++)
			zrt_boot_slot(flash, &tag, slot);
	}

	return CMD_RET_FAILURE;
}

U_BOOT_LONGHELP(zrt,
	"info - show the Zeratul tag\n"
	"zrt boot [1|2] - boot the tag's system (slot 1, then slot 2)");

U_BOOT_CMD_WITH_SUBCMDS(zrt, "Ingenic Zeratul tag boot", zrt_help_text,
	U_BOOT_SUBCMD_MKENT(info, 1, 1, do_zrt_info),
	U_BOOT_SUBCMD_MKENT(boot, 2, 0, do_zrt_boot));
