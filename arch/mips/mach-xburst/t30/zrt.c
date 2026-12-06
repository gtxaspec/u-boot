// SPDX-License-Identifier: GPL-2.0+
/*
 * Ingenic T30: the Zeratul loader's write-back window
 *
 * The SPL runs write-through so that no dirty line reaches the L2 the boot
 * ROM leaves uninitialised (see soc.c). By the time the system loads the L2
 * has been washed, so the loader may run write-back, as long as both levels
 * are written back before it returns to write-through.
 */

#include <cpu_func.h>
#include <asm/mipsregs.h>
#include <mach/zrt.h>

static u32 zrt_config0;

void zrt_writeback_begin(void)
{
	zrt_config0 = read_c0_config();
	write_c0_config((zrt_config0 & ~CONF_CM_CMASK) |
			CONF_CM_CACHABLE_NONCOHERENT);
	__asm__ __volatile__("ehb");
}

void zrt_writeback_end(void)
{
	flush_dcache_all();
	invalidate_icache_all();
	write_c0_config(zrt_config0);
	__asm__ __volatile__("ehb");
}
