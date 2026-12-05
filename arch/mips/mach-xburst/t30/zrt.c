// SPDX-License-Identifier: GPL-2.0+
/*
 * Ingenic T30: the Zeratul loader's write-back window
 *
 * The SPL runs write-through so that no dirty line reaches the L2 the boot
 * ROM leaves uninitialised (see soc.c). By the time the system loads the L2
 * has been washed, so the loader may run write-back, as long as both levels
 * are written back before it returns to write-through.
 */

#include <asm/addrspace.h>
#include <asm/cacheops.h>
#include <asm/mipsregs.h>
#include <mach/zrt.h>

static u32 zrt_config0;

/* Index write-back and invalidate of a whole cache level */
static void zrt_cache_index(int op, ulong sets, ulong line, ulong ways)
{
	ulong a, end = CKSEG0 + sets * line * ways;

	for (a = CKSEG0; a < end; a += line)
		mips_cache(op, (void *)a);
}

void zrt_writeback_begin(void)
{
	zrt_config0 = read_c0_config();
	write_c0_config((zrt_config0 & ~CONF_CM_CMASK) |
			CONF_CM_CACHABLE_NONCOHERENT);
	__asm__ __volatile__("ehb");
}

void zrt_writeback_end(void)
{
	u32 c1 = read_c0_config1(), c2 = read_c0_config2();
	ulong sl = (c2 & MIPS_CONF2_SL) >> MIPS_CONF2_SL_SHF;

	zrt_cache_index(INDEX_WRITEBACK_INV_D,
			64UL << ((c1 & MIPS_CONF1_DS) >> MIPS_CONF1_DS_SHF),
			2UL << ((c1 & MIPS_CONF1_DL) >> MIPS_CONF1_DL_SHF),
			((c1 & MIPS_CONF1_DA) >> MIPS_CONF1_DA_SHF) + 1);
	__asm__ __volatile__("sync" : : : "memory");
	if (sl) {
		zrt_cache_index(INDEX_WRITEBACK_INV_SD,
				64UL << ((c2 & MIPS_CONF2_SS) >> MIPS_CONF2_SS_SHF),
				2UL << sl,
				((c2 & MIPS_CONF2_SA) >> MIPS_CONF2_SA_SHF) + 1);
		__asm__ __volatile__("sync" : : : "memory");
	}
	zrt_cache_index(INDEX_INVALIDATE_I,
			64UL << ((c1 & MIPS_CONF1_IS) >> MIPS_CONF1_IS_SHF),
			2UL << ((c1 & MIPS_CONF1_IL) >> MIPS_CONF1_IL_SHF),
			((c1 & MIPS_CONF1_IA) >> MIPS_CONF1_IA_SHF) + 1);
	write_c0_config(zrt_config0);
	__asm__ __volatile__("ehb");
}
