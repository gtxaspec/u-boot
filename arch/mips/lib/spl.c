// SPDX-License-Identifier: GPL-2.0+
/*
 * Copyright (C) 2020 Stefan Roese <sr@denx.de>
 */

#include <cpu_func.h>
#include <log.h>
#include <spl.h>

void __noreturn jump_to_image(struct spl_image_info *spl_image)
{
	typedef void __noreturn (*image_entry_noargs_t)(void);
	image_entry_noargs_t image_entry =
		(image_entry_noargs_t)spl_image->entry_point;

	/* Flush cache before jumping to application */
	flush_cache((unsigned long)spl_image->load_addr, spl_image->size);

	debug("image entry point: 0x%lx\n", spl_image->entry_point);
	image_entry();
}

__weak void spl_mips_linux_legacy_args(int *argc, char ***argv)
{
	*argc = 0;
	*argv = NULL;
}

void __noreturn jump_to_image_linux(struct spl_image_info *spl_image)
{
	typedef void __noreturn (*kernel_entry_t)(ulong a0, ulong a1, ulong a2,
						  ulong a3);
	kernel_entry_t kernel = (kernel_entry_t)spl_image->entry_point;
	char **argv;
	int argc;

	flush_cache(spl_image->load_addr, spl_image->size);

	/* UHI boot protocol with a device tree, argc/argv without */
	if (spl_image->arg)
		kernel(-2, (ulong)spl_image->arg, 0, 0);

	spl_mips_linux_legacy_args(&argc, &argv);
	kernel(argc, (ulong)argv, 0, 0);
}
