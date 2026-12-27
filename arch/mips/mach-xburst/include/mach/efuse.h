/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * Ingenic XBurst per-die eFUSE chip serial.
 */

#ifndef __MACH_XBURST_EFUSE_H__
#define __MACH_XBURST_EFUSE_H__

#include <linux/types.h>

/*
 * Read the SoC's 128-bit per-die eFUSE chip serial into s[0..3]. The serial
 * sits at the same fixed address across the XBurst T-series.
 *
 * On a T20 s[0..2] read zero although the chip ID is fused. The MAC address is
 * derived from these values, in Linux too, so they must stay as they are.
 */
void xburst_chip_serial(u32 s[4]);

/* The same serial with the T20's real chip ID in s[0..2]. */
void xburst_chip_id(u32 s[4]);

#endif /* __MACH_XBURST_EFUSE_H__ */
