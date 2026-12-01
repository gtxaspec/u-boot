/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * Ingenic hardware LZMA decompressor.
 *
 * It decodes Ingenic's own "JZLZMA" container: a little-endian dictionary
 * size, the unpacked size, then a bit-packed (not range-coded) LZMA stream.
 */

#ifndef __MACH_XBURST_LZMA_H
#define __MACH_XBURST_LZMA_H

#include <linux/errno.h>
#include <linux/types.h>

/**
 * xburst_lzma_decompress() - decode a JZLZMA blob with the SoC's engine
 * @src: the blob, from its dictionary size word
 * @len: its length
 * @dst: where to unpack to; the engine does not bound its output
 * @dst_len: set to the unpacked size
 * Return: 0, -ENODEV without an engine, -ETIMEDOUT, or -EIO on a bad stream
 */
#if CONFIG_IS_ENABLED(XBURST_LZMA)
int xburst_lzma_decompress(const void *src, size_t len, void *dst,
			   size_t *dst_len);

/**
 * xburst_lzma_setup() - set the engine's clocks up without using it
 *
 * The ISP needs the same VPU and IVDC clocks, at the same rate, and cannot
 * be started before this either.
 *
 * Return: 0, or -ENODEV without an engine
 */
int xburst_lzma_setup(void);
#else
static inline int xburst_lzma_setup(void)
{
	return -ENODEV;
}

static inline int xburst_lzma_decompress(const void *src, size_t len,
					 void *dst, size_t *dst_len)
{
	return -ENODEV;
}
#endif

#endif
