/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * Ingenic A1 variants, as named in the eFUSE
 */

#ifndef __MACH_A1_VARIANT_H__
#define __MACH_A1_VARIANT_H__

#include <asm/io.h>
#include <linux/types.h>

#define A1_EFUSE_VARIANT	0xb3540250

#define A1_VARIANT_A1N		0x1111
#define A1_VARIANT_A1L		0x3333

/* 0 on a chip without a variant in its eFUSE */
static inline u32 a1_variant(void)
{
	return readl((void __iomem *)A1_EFUSE_VARIANT) >> 16;
}

/*
 * The DDR table is the A1N's, 804 MHz. Ingenic runs the A1L at that clock too,
 * but the A1NT and A1X at 700 MHz.
 */
static inline bool a1_ddr_804m_ok(u32 variant)
{
	return variant == A1_VARIANT_A1N || variant == A1_VARIANT_A1L;
}

#endif /* __MACH_A1_VARIANT_H__ */
