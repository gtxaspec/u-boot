// SPDX-License-Identifier: GPL-2.0+
/*
 * Ingenic T30 PLL and clock setup (SPL)
 *
 * T30 has APLL (CPU), MPLL (DDR/peripheral) and VPLL; the SPL only needs
 * APLL + MPLL (VPLL is left at reset and is modelled by the clk-t30 DM driver
 * in U-Boot proper). The per-SKU APLL/MPLL setpoints (exact vendor
 * CONFIG_SYS_*_MNOD words, non-uniform M/N/OD, taken verbatim) and the CPCCR
 * divider word are elements [0..2] of the &ddr node's "ingenic,sdram-params"
 * array; the UCLASS_RAM probe (drivers/ram/ingenic/ddr_t31.c) reads them and
 * calls pll_init_params() before bringing DDR up, in the first loader stage.
 *
 * Copyright (c) 2019 Ingenic Semiconductor Co.,Ltd
 */

#include <stdio.h>
#include <time.h>
#include <asm/io.h>
#include <linux/errno.h>
#include <mach/t30.h>

static void cpm_writel(u32 val, unsigned int off)
{
	writel(val, (void __iomem *)(CPM_BASE + off));
}

static u32 cpm_readl(unsigned int off)
{
	return readl((void __iomem *)(CPM_BASE + off));
}

static void pll_set(unsigned int reg, u32 mnod)
{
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
 * Bring up APLL/MPLL + the CPCCR dividers from explicit setpoints, before DDR
 * is brought up. VPLL is left at reset (not needed for the SPL console/DDR).
 */
void pll_init_params(u32 apll, u32 mpll, u32 cpccr)
{
	pll_set(CPM_CPAPCR, apll);
	pll_set(CPM_CPMPCR, mpll);
	cpccr_init(cpccr);
}

void clk_ungate_uart(unsigned int idx)
{
	u32 clkgr0 = cpm_readl(CPM_CLKGR0);

	clkgr0 &= ~(CPM_CLKGR0_UART0 << idx);
	cpm_writel(clkgr0, CPM_CLKGR0);
}

/**
 * t30_pll_start() - start a PLL that is not running yet
 * @reg: CPM_CPVPCR or CPM_CPEPCR
 * @mnod: PLL setting without PLLEN; 0 leaves the PLL alone
 *
 * Unlike pll_set(), wait for the lock 10 ms at most: a setting the PLL
 * does not lock on is reported and the boot goes on, so that it fails
 * visibly in Linux instead of hanging the SPL.
 *
 * Return: 0, or -ETIMEDOUT when the PLL did not lock
 */
int t30_pll_start(unsigned int reg, u32 mnod)
{
	ulong start;

	if (!mnod || (cpm_readl(reg) & PLL_PLLON))
		return 0;

	cpm_writel(mnod | PLL_PLLEN, reg);
	start = get_timer(0);
	while (!(cpm_readl(reg) & PLL_PLLON)) {
		if (get_timer(start) > 10) {
			printf("PLL %#x: no lock\n", reg);
			return -ETIMEDOUT;
		}
	}

	return 0;
}
