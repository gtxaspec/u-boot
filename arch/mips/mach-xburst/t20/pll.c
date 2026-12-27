// SPDX-License-Identifier: GPL-2.0+
/*
 * Ingenic T20 PLL and clock setup (SPL)
 *
 * T20 has APLL (CPU), MPLL (DDR/peripheral) and VPLL; the SPL only needs
 * APLL + MPLL (VPLL is left at reset and is modelled by the clk-t20 DM
 * driver in U-Boot proper). T20 uses the T31/T23-style M/N/OD1/OD0 PLL
 * encoding (PLLM[31:20] PLLN[19:14] PLLOD1[13:11] PLLOD0[10:8], enable
 * bit0, PLL_ON bit3 - NO PLLRG). The per-SKU APLL/MPLL setpoints (exact
 * vendor CONFIG_SYS_*_MNOD words, verbatim) and the CPCCR divider word are
 * elements [0..2] of the &ddr node's "ingenic,sdram-params" devicetree
 * array; the TPL's UCLASS_RAM probe reads them from the dtoc-baked platdata
 * and calls pll_init_params() before driver model / DDR are up (T20's DWC
 * controller hangs on any pre-DDR DRAM access, so PLL + DDR come up first).
 *
 * Copyright (c) 2019 Ingenic Semiconductor Co.,Ltd
 */

#include <asm/io.h>
#include <mach/t20.h>

static void cpm_writel(u32 val, unsigned int off)
{
	writel(val, (void __iomem *)(CPM_BASE + off));
}

static u32 cpm_readl(unsigned int off)
{
	return readl((void __iomem *)(CPM_BASE + off));
}

/*
 * A PLL the bootrom already runs is left alone, as the stock SPL does: on a
 * T20Z the CPU runs from the bootrom's APLL, and retuning it under the CPU
 * hangs the TPL.
 */
static void pll_set(unsigned int reg, u32 mnod)
{
	if (cpm_readl(reg) & PLL_PLLON)
		return;

	cpm_writel(mnod | PLL_PLLEN, reg);
	while (!(cpm_readl(reg) & PLL_PLLON))
		;
}

static void cpccr_init(u32 cpccr_cfg)
{
	u32 cpccr;

	/* Program the dividers (low 24 bits), enable the divider write. */
	cpccr = (cpm_readl(CPM_CPCCR) & (0xff << 24)) |
		(cpccr_cfg & ~(0xff << 24)) | (7 << 20);
	cpm_writel(cpccr, CPM_CPCCR);
	while (cpm_readl(CPM_CPCSR) & 0x7)
		;

	/* Program the clock source selects (high 8 bits). */
	cpccr = (cpccr_cfg & (0xff << 24)) |
		(cpm_readl(CPM_CPCCR) & ~(0xff << 24));
	cpm_writel(cpccr, CPM_CPCCR);
}

/*
 * Bring up APLL/MPLL + the CPCCR dividers from explicit setpoints. The TPL
 * calls this from its UCLASS_RAM probe (dtoc platdata, no libfdt).
 */
void pll_init_params(u32 apll, u32 apll_frac, u32 mpll, u32 cpccr)
{
	/*
	 * Vendor order: program the APLL fractional register before the
	 * M/N/OD + enable write. The stock APLL grades are fractional
	 * (860.16 MHz = 0xae147a, 712.704 MHz = 0x645a1c); 0 leaves the
	 * fraction at reset for integer setpoints.
	 */
	if (apll_frac)
		cpm_writel(apll_frac, CPM_CPAPACR);
	pll_set(CPM_CPAPCR, apll);
	pll_set(CPM_CPMPCR, mpll);
	/* VPLL left at reset; not needed for SPL console/DDR. */
	cpccr_init(cpccr);
}

void clk_ungate_uart(unsigned int idx)
{
	u32 clkgr0 = cpm_readl(CPM_CLKGR0);

	clkgr0 &= ~(CPM_CLKGR0_UART0 << idx);
	cpm_writel(clkgr0, CPM_CLKGR0);
}
