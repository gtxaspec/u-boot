// SPDX-License-Identifier: GPL-2.0+
/*
 * Ingenic T30 cache maintenance for the SPL and the TPL.
 *
 * The generic MIPS flush_cache() walks the range line by line with hit
 * operations on L1 D, L2 and L1 I. Before a falcon boot that range is the
 * whole kernel image (~4 MB, ~360000 cache operations, ~125 ms on a T30N),
 * although the caches hold 32 + 32 + 128 KiB only. From the size of the
 * caches on, write back and invalidate them whole by index instead, with
 * flush_dcache_all() (L1 D, then L2) and invalidate_icache_all() (L1 I),
 * the hooks of cpu_func.h that the MIPS code otherwise does not provide.
 *
 * The index operations write back whatever an L2 line holds. They are
 * only safe once t30_l2_wash() (soc.c) has replaced the stale lines the
 * ROM leaves in the L2, which the SPL does before any large flush. The
 * TPL never runs the wash; it only flushes the SPL it loaded (less than
 * the size of the caches), which takes the hit operations.
 */

#include <cpu_func.h>
#include <asm/cache.h>
#include <asm/cacheops.h>
#include <asm/io.h>
#include <asm/mipsregs.h>
#include <asm/system.h>

struct t30_cache {
	unsigned long line;
	unsigned long size;
};

/* L1 geometry from Config1: shift of the line size, sets, associativity */
static struct t30_cache t30_l1(u32 c1, int lshf, int sshf, int ashf)
{
	struct t30_cache c;
	unsigned int l = (c1 >> lshf) & 7;

	c.line = l ? 2UL << l : 0;
	c.size = (64UL << ((c1 >> sshf) & 7)) * c.line * (((c1 >> ashf) & 7) + 1);
	return c;
}

/* L2 geometry from Config2 (SL, SS, SA) */
static struct t30_cache t30_l2(u32 c2)
{
	struct t30_cache c;
	unsigned int l = (c2 >> 4) & 0xf;

	c.line = l ? 2UL << l : 0;
	c.size = (64UL << ((c2 >> 8) & 0xf)) * c.line * ((c2 & 0xf) + 1);
	return c;
}

/* the cache op has to be a constant: a macro, as cache_loop() of cache.c */
#define t30_cache_loop(start, end, line, op) do {			\
	unsigned long __l = (line), __e = (end), __a;			\
									\
	if (!__l)							\
		break;							\
	for (__a = (start) & ~(__l - 1); __a < __e; __a += __l)		\
		mips_cache(op, (void *)__a);				\
} while (0)

/* the geometry of L1 D, L1 I and L2 */
static void t30_caches(struct t30_cache *d, struct t30_cache *i,
		       struct t30_cache *s)
{
	u32 c1 = read_c0_config1();

	*d = t30_l1(c1, MIPS_CONF1_DL_SHF, MIPS_CONF1_DS_SHF, MIPS_CONF1_DA_SHF);
	*i = t30_l1(c1, MIPS_CONF1_IL_SHF, MIPS_CONF1_IS_SHF, MIPS_CONF1_IA_SHF);
	*s = t30_l2(read_c0_config2());
}

/* Write back and invalidate L1 D and L2, whole, by index */
void flush_dcache_all(void)
{
	struct t30_cache d, i, s;

	t30_caches(&d, &i, &s);
	t30_cache_loop(CKSEG0, CKSEG0 + d.size, d.line, INDEX_WRITEBACK_INV_D);
	sync();
	t30_cache_loop(CKSEG0, CKSEG0 + s.size, s.line, INDEX_WRITEBACK_INV_SD);
	sync();
}

/* Invalidate L1 I, whole, by index; after flush_dcache_all() for new code */
void invalidate_icache_all(void)
{
	struct t30_cache d, i, s;

	t30_caches(&d, &i, &s);
	t30_cache_loop(CKSEG0, CKSEG0 + i.size, i.line, INDEX_INVALIDATE_I);
	/* ensure cache ops complete before any further memory accesses */
	sync();
	instruction_hazard_barrier();
}

void flush_cache(ulong start_addr, ulong size)
{
	struct t30_cache d, i, s;
	unsigned long end = start_addr + size;

	if (!size)
		return;

	t30_caches(&d, &i, &s);
	if (size >= d.size + s.size) {
		flush_dcache_all();
		invalidate_icache_all();
		return;
	}

	t30_cache_loop(start_addr, end, d.line, HIT_WRITEBACK_INV_D);
	sync();
	t30_cache_loop(start_addr, end, s.line, HIT_WRITEBACK_INV_SD);
	sync();
	t30_cache_loop(start_addr, end, i.line, HIT_INVALIDATE_I);
	/* ensure cache ops complete before any further memory accesses */
	sync();
	instruction_hazard_barrier();
}
