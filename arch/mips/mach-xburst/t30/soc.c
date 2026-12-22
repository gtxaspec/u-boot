// SPDX-License-Identifier: GPL-2.0+
/*
 * Ingenic T30 SoC SPL bring-up
 *
 * This SPL is DRAM-resident: the TPL (tpl.c) runs first in the cache-as-RAM
 * window, brings up PLL + DDR (the shared XBurst1 Innophy driver ddr_t31.c via
 * the UCLASS_RAM probe), then loads this SPL from SPI-NOR into real DRAM and
 * jumps to it. So none of the cache-as-RAM gymnastics the old single-stage SPL
 * needed (imperative pre-DM DDR, the self_complete() tail read past the 0x6800
 * ROM cap, the to_dram() re-read) apply here.
 *
 * T30's one remaining quirk is the dead L2: the gen-1 ROM enables it (Config7
 * bit 1) but never runs its cache_init, so it cannot be software-initialised
 * and its stale reset tags corrupt cached DRAM fetches. The SPL handles this
 * the same proven way the old single-stage SPL did, only simpler now that it is
 * DRAM-resident:
 *   - board_init_f switches K0 to 1 as its first act. On XBurst1 that is not
 *     a write-through cache but uncached reads and combined writes, so no
 *     load or store goes through the dead L2. Set before gd/DRAM is touched (no
 *     cached-then-uncached gap), and the cached ABI prologue saves are never
 *     read back (board_init_f never returns).
 *   - t30_l2_wash() then drops L1 (nothing in it is needed), switches K0 to
 *     write-back and streams ~4 MB of clean DRAM through L1+L2 so every set/way
 *     is refilled. From then on the L2 is an ordinary cache: dirty lines in it
 *     are fine, and the index operations of flush_dcache_all() (t30/cache.c),
 *     which flush_cache() takes for large ranges, write it back. The rest of
 *     the SPL runs write-back, like that of the other XBurst1 SoCs.
 *   - the Zeratul falcon loader (XBURST_ZRT_UNPACK_WRITEBACK) relies on that:
 *     it reads the tag and loads and unpacks the kernel and the ramdisk
 *     with K0 write-back, then writes back and invalidates L1 and L2 whole.
 *   - spl_board_prepare_for_boot() flushes and hands U-Boot proper an uncached
 *     K0; its start.S re-inits the caches (mips_cache_reset), so it runs cached.
 *     A falcon boot hands Linux a write-back K0 (K0 = 3) after the same flush.
 * The flow is otherwise the plain T31/T23 one: fdtdec + the DM scan, the
 * UCLASS_RAM probe records the (already-up) DRAM size, and board_init_r() reads
 * U-Boot proper from SPI-NOR via the DM SFC driver, LZMA-decompresses it and
 * jumps.
 *
 * Copyright (c) 2019 Ingenic Semiconductor Co.,Ltd
 */

#include <config.h>
#include <cpu_func.h>
#include <dm.h>
#include <fdtdec.h>
#include <hang.h>
#include <init.h>
#include <ram.h>
#include <spl.h>
#include <asm/cache.h>
#include <asm/global_data.h>
#include <asm/io.h>
#include <asm/sections.h>
#include <linux/string.h>
#include <mach/t30.h>
#include <mach/zrt.h>

DECLARE_GLOBAL_DATA_PTR;

static void spl_put_hex(u32 v)
{
	static const char hex[] = "0123456789abcdef";
	int i;

	t30_spl_puts("0x");
	for (i = 28; i >= 0; i -= 4)
		t30_spl_putc(hex[(v >> i) & 0xf]);
}

/*
 * Verify DRAM up to the DT-selected SKU size (T30L/T30N are 64 MB, T30X/T30A
 * 128 MB). Two passes:
 *
 *  1. Stuck-bit: walk patterns at offsets within [0, size) at both the
 *     KSEG1 (uncached) and KSEG0 (cached) windows.
 *  2. Alias: write a unique marker per offset across [0, size) via KSEG1, then
 *     read them all back. If the DDR controller is configured larger than the
 *     populated part the high offsets wrap onto the low ones and the markers
 *     collide - so "DDR OK" actually proves the size/geometry.
 */
static int dram_verify(u32 size)
{
	static const u32 pat[] = {
		0x00000000, 0xffffffff, 0xa5a5a5a5, 0x5a5a5a5a,
		0xdeadbeef, 0x12345678,
	};
	const u32 offs[] = {
		0x0, 0x4, 0x100000, size / 4, size / 2, size - 4,
	};
	const u32 bases[] = { 0xa0000000, 0x80000000 };
	int b, o, p;

	for (b = 0; b < 2; b++) {
		for (o = 0; o < (int)ARRAY_SIZE(offs); o++) {
			void __iomem *a =
				(void __iomem *)(uintptr_t)(bases[b] + offs[o]);

			for (p = 0; p < (int)ARRAY_SIZE(pat); p++) {
				writel(pat[p], a);
				if (readl(a) != pat[p]) {
					t30_spl_puts("T30 SPL: DDR FAIL @");
					spl_put_hex((u32)(uintptr_t)a);
					t30_spl_puts(" wrote ");
					spl_put_hex(pat[p]);
					t30_spl_puts(" read ");
					spl_put_hex(readl(a));
					t30_spl_putc('\n');
					return -1;
				}
			}
		}
	}

	for (o = 0; o < (int)ARRAY_SIZE(offs); o++)
		writel(0xa5000000 | offs[o],
		       (void __iomem *)(uintptr_t)(0xa0000000 + offs[o]));
	for (o = 0; o < (int)ARRAY_SIZE(offs); o++) {
		void __iomem *a = (void __iomem *)(uintptr_t)(0xa0000000 + offs[o]);

		if (readl(a) != (0xa5000000 | offs[o])) {
			t30_spl_puts("T30 SPL: DDR ALIAS @");
			spl_put_hex((u32)(uintptr_t)a);
			t30_spl_puts(" read ");
			spl_put_hex(readl(a));
			t30_spl_puts(" (controller mis-sized vs part)\n");
			return -1;
		}
	}
	return 0;
}

/*
 * Evict the gen-1 ROM's stale, un-init'd L2 before the heavy board_init_r
 * working set. XBurst1 has no op that drops an L2 line without writing it
 * back, but the L2 is an ordinary set-associative cache, so evict the stale
 * lines the ordinary way:
 *   1. drop L1 with Index-Store-Tag (no writeback - at K0 = 1 no store of the
 *      SPL went into it). On the T30 every L1 index op also writes back and
 *      invalidates the L2 set at that index, so this already empties the L2;
 *   2. "cache-wash": switch K0 to write-back and stream ~4 MB of clean, untouched
 *      high DRAM through L1+L2 so every set/way is refilled and any stale
 *      reset-tag line is pushed out. At K0 = 1 the loads would bypass both
 *      caches and wash nothing.
 * K0 stays write-back. After this, cached access to the SPL's working set
 * misses and refills from real DRAM instead of false-hitting a stale L2 tag.
 */
static void t30_l2_wash(void)
{
	unsigned long a;
	unsigned long p = 0x82000000UL, e = 0x82400000UL;
	unsigned int c0;

	__asm__ __volatile__("mtc0 $0, $28, 0");	/* TagLo = 0 */
	for (a = 0x80000000UL; a != 0x80008000UL; a += 0x20)
		__asm__ __volatile__(".set push; .set noreorder;"
				     "cache 0x08, 0(%0);"	/* Index-Store-Tag I */
				     "cache 0x09, 0(%0);"	/* Index-Store-Tag D */
				     ".set pop" : : "r" (a) : "memory");
	__asm__ __volatile__("sync");

	__asm__ __volatile__("mfc0 %0, $16, 0" : "=r" (c0));
	c0 = (c0 & ~7u) | 3u;
	__asm__ __volatile__("mtc0 %0, $16, 0; ehb" : : "r" (c0));

	/*
	 * Register-only wash (load to $zero, counter in a register, no stack
	 * touch) so its own loop state is never evicted mid-stream.
	 */
	__asm__ __volatile__(".set push; .set noreorder;"
		"1: lw $0, 0(%0);"
		"   bne %0, %1, 1b;"
		"   addiu %0, %0, 0x20;"
		".set pop"
		: "+r" (p) : "r" (e) : "memory");
	__asm__ __volatile__("sync");
}

gd_t gdata __section(".bss");

/*
 * Called by the SPL framework right before it jumps to U-Boot proper.
 * board_init_r decompressed U-Boot through the write-back caches, so write L1
 * and L2 back to DRAM, then hand off UNCACHED (K0 = 2).
 * flush_cache() itself leaves stack lines dirty in L1. jump_to_image() calls
 * it again, which would write them over the by then uncached stack. So write
 * both levels back once more, with no store between that and the K0 change.
 * U-Boot proper's start.S runs mips_cache_reset (CONFIG_MIPS_CACHE_SETUP), which
 * invalidates the caches and re-enables K0 cachable cleanly - so U-Boot proper
 * and the kernel still run cached. Entering U-Boot proper cached hangs (it
 * inherits the SPL's live cache state over the dead L2); the uncached hand-off
 * is the proven-good path.
 *
 * Linux gets a cached KSEG0 instead, as the vendor loaders give it. Linux
 * 3.10 applies cca= only at the end of setup_arch; entered uncached, it
 * clears its BSS and builds the memory map at ~5 MB/s, which takes ~200 ms
 * on a T30N. On the way to Linux the SPL framework calls
 * spl_board_prepare_for_linux() first (the Zeratul loader's, which notes it
 * for zrt_booting_linux()), then this, then jump_to_image_linux(), which
 * flushes the kernel image again before it jumps.
 */
void spl_board_prepare_for_boot(void)
{
	unsigned long d = 0x80000000UL, l2 = 0x80000000UL;
	unsigned int c0;

	flush_cache(0x80000000, 0x00c00000);

	__asm__ __volatile__("mfc0 %0, $16, 0" : "=r" (c0));
	/* K0 = 3 (cachable, write-back) for Linux, 2 (uncached) otherwise */
	c0 = (c0 & ~7u) | (zrt_booting_linux() ? 3u : 2u);
	__asm__ __volatile__(".set push; .set noreorder;"
		"1: cache 0x01, 0(%0);"		/* Index-Writeback-Inv D */
		"   addiu %0, %0, 0x20;"
		"   bne %0, %2, 1b;"
		"   nop;"
		"   sync;"
		"2: cache 0x03, 0(%1);"		/* Index-Writeback-Inv L2 */
		"   addiu %1, %1, 0x20;"
		"   bne %1, %3, 2b;"
		"   nop;"
		"   sync;"
		"   mtc0 %4, $16, 0;"
		"   ehb;"
		".set pop"
		: "+&r" (d), "+&r" (l2)
		: "r" (0x80008000UL), "r" (0x80020000UL), "r" (c0) : "memory");
}

void board_init_f(ulong dummy)
{
	struct udevice *dev;
	struct ram_info ram;
	unsigned int c0;

	/*
	 * Keep loads and stores out of the caches (Config0.K0 = 1: uncached
	 * reads, combined writes) until t30_l2_wash() has replaced what the gen-1
	 * ROM left in the L2. Set first, before gd or any DRAM write; the cached
	 * ABI prologue saves above are never read back (board_init_f does not
	 * return).
	 */
	__asm__ __volatile__("mfc0 %0, $16, 0" : "=r" (c0));
	c0 = (c0 & ~7u) | 1u;
	__asm__ __volatile__("mtc0 %0, $16, 0; ehb" : : "r" (c0));

	/*
	 * The mask ROM leaves a usable EXTAL-based clock, so the console works
	 * before the PLLs are up - bring it up first so any later hang still
	 * produces output.
	 */
	clk_ungate_uart(T30_CONSOLE_UART);
	/*
	 * UART0 debug console: the DM console stays on UART1, which needs
	 * its clock too or its first putc waits forever.
	 */
	if (T30_CONSOLE_UART != 1)
		clk_ungate_uart(1);
	t30_spl_serial_init();

	memset(__bss_start, 0, (size_t)__bss_end - (size_t)__bss_start);
	gd = &gdata;
	/* Without the cache geometry the cache flushes of this stage do nothing */
	mips_cache_probe();

	/*
	 * Wash the stale L2 now, before fdtdec/the DM scan/board_init_r read
	 * through the cache, and run write-back from here on. No store so far
	 * went into L1, so the drop + wash lose no live data.
	 */
	t30_l2_wash();

	if (fdtdec_setup())
		hang();
	if (spl_init())
		hang();
	if (uclass_first_device_err(UCLASS_RAM, &dev))
		hang();
	if (ram_get_info(dev, &ram))
		hang();
	dram_verify((u32)ram.size);

	preloader_console_init();
	if (!IS_ENABLED(CONFIG_SPL_MMC))
		t30_spl_sfc_clk_init();
	board_init_r(NULL, 0);
	__builtin_unreachable();
}

u32 spl_boot_device(void)
{
	/* MSC/SD cold-boot loads U-Boot from the SD via the SPL MMC path. */
	if (IS_ENABLED(CONFIG_SPL_MMC))
		return BOOT_DEVICE_MMC1;

	return BOOT_DEVICE_SPI;
}
