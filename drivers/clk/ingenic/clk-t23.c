// SPDX-License-Identifier: GPL-2.0+
/*
 * Ingenic T23 CGU (Clock/Power Manager) clock driver.
 *
 * The SPL brings up the PLLs and the CPU/DDR/bus dividers imperatively
 * (it is size-constrained and runs before DM); this driver runs in
 * U-Boot proper and models the leaf peripheral clocks the U-Boot
 * drivers actually consume: it recalculates the PLL rates from the CPM
 * registers and provides get_rate / set_rate / enable / disable for
 * SFC, MMC and the GMAC PHY clock.
 *
 * T23 shares the XBurst1 CGU model with T31; the leaf-clock CDR/gate
 * table is identical (same SSICDR/MSC0CDR/MACCDR offsets and CLKGR
 * bits). The only delta is that T23 has no VPLL, so the CDR source
 * mux only selects sclka(~APLL) or MPLL.
 */

#include <clk-uclass.h>
#include <dm.h>
#include <dm/device_compat.h>
#include <asm/io.h>
#include <linux/bitops.h>
#include <linux/delay.h>
#include <dt-bindings/clock/ingenic,t23-cgu.h>

#define T23_CLK_COUNT		(T23_CLK_IVDC + 1)

/*
 * CPM is at physical 0x10000000; access it through the uncached MIPS
 * KSEG1 window, exactly like the other proven drivers (ingenic_sfc,
 * dwmac_ingenic).
 */
#define T23_CPM_BASE		0xb0000000

#define CPM_CPCCR		0x00
#define CPM_CPAPCR		0x10	/* APLL */
#define CPM_CPMPCR		0x14	/* MPLL */
#define CPM_CLKGR0		0x20
#define CPM_CLKGR1		0x28
#define CPM_AVPUCDR		0x30
#define CPM_MACCDR		0x54
#define CPM_MSC0CDR		0x68
#define CPM_SSICDR		0x74
#define CPM_CIMCDR		0x7c
#define CPM_ISPCDR		0x80

#define EXT_RATE		24000000UL
#define RTC_RATE		32768UL

/* CDR source field [31:30]: 0=sclka(~apll) 1=mpll (T23 has no vpll) */
#define CDR_SRC_SHIFT		30
#define CDR_SRC_MASK		(3u << CDR_SRC_SHIFT)
#define CDR_SRC_SCLKA		0
#define CDR_SRC_MPLL		1
#define CDR_DIV_MASK		0xffu

/* CPxPCR PLL lock status (bit 3 = PLL stable). */
#define PLL_ON			BIT(3)

struct t23_clk_desc {
	u16 cdr;	/* CPM CDR register offset, 0 = no divider */
	u8 ce;		/* clock-change-enable bit in cdr */
	u8 busy;	/* divider-busy bit in cdr */
	u8 stop;	/* clock-stop bit in cdr */
	u16 gate_reg;	/* CLKGR0/CLKGR1 offset, 0xffff = no gate */
	u8 gate_bit;	/* gate bit (set = clock disabled) */
	u8 exact;	/* rate must divide exactly; may retarget the source */
	u8 keep_src;	/* a rate change keeps the selected source */
};

#define NO_GATE 0xffff

/*
 * Leaf clocks U-Boot's drivers reference by the canonical binding ID.
 * Identical CDR/gate map to T31 (same XBurst1 CGU IP): SFC folds the
 * SSIPLL divider + SFC gate, GMAC folds the MAC-PHY divider + GMAC
 * gate. T23 has a single MSC (MSC0).
 */
static const struct t23_clk_desc t23_clks[T23_CLK_COUNT] = {
	[T23_CLK_SFC]  = { CPM_SSICDR, 28, 27, 26, CPM_CLKGR0, 20 },
	[T23_CLK_MSC0] = { CPM_MSC0CDR, 29, 28, 27, CPM_CLKGR0, 4 },
	/*
	 * The GMAC leaf feeds the RMII PHY 50 MHz reference (+-50 ppm):
	 * exact division required. T23 has no VPLL, so the only
	 * alternative source is SCLKA; every current SKU's MPLL
	 * (1200/1000) divides 50 MHz exactly, making the retarget a
	 * safety net.
	 */
	[T23_CLK_GMAC] = { CPM_MACCDR, 29, 28, 27, CPM_CLKGR1, 4, 1 },
	/*
	 * Kernel-consumed leaves with no U-Boot driver: modeled so the
	 * cgu node's assigned-clock-parents can pin their source muxes
	 * to the vendor bootloader contract (AVPU/ISP/CIM = MPLL, per
	 * the vendor cgu_clk_sel table; T23 has no VPLL). The 3.10
	 * kernel's cgu_set_parent silently drops parent-only changes,
	 * so a driver's parent request only lands when the inherited
	 * selector already agrees. Parents only; rates stay the OS's
	 * business.
	 */
	[T23_CLK_VPU]  = { CPM_AVPUCDR, 29, 28, 27, CPM_CLKGR1, 0 },
	[T23_CLK_ISP]  = { CPM_ISPCDR, 29, 28, 27, NO_GATE, 0 },
	[T23_CLK_CIM]  = { CPM_CIMCDR, 29, 28, 27, NO_GATE, 0, 0, 1 },
	[T23_CLK_SMB0] = { 0, 0, 0, 0, CPM_CLKGR0, 7 },
	[T23_CLK_SMB1] = { 0, 0, 0, 0, CPM_CLKGR0, 8 },
	[T23_CLK_UART1] = { 0, 0, 0, 0, CPM_CLKGR0, 15 },
	[T23_CLK_SADC]  = { 0, 0, 0, 0, CPM_CLKGR0, 13 },
	[T23_CLK_OTG]  = { 0, 0, 0, 0, CPM_CLKGR0, 3 },
	[T23_CLK_TCU]  = { 0, 0, 0, 0, CPM_CLKGR0, 30 },
	[T23_CLK_OST]  = { 0, 0, 0, 0, CPM_CLKGR1, 11 },
	[T23_CLK_IVDC] = { 0, 0, 0, 0, CPM_CLKGR1, 3 },
	[T23_CLK_RISCV] = { 0, 0, 0, 0, CPM_CLKGR0, 28 },
};

struct t23_cgu_priv {
	void __iomem *base;
};

static u32 cpm_r(struct t23_cgu_priv *p, u32 off)
{
	return readl(p->base + off);
}

static void cpm_w(struct t23_cgu_priv *p, u32 off, u32 v)
{
	writel(v, p->base + off);
}

static ulong pll_rate(struct t23_cgu_priv *p, u32 reg)
{
	u32 v = cpm_r(p, reg);
	u32 m = (v >> 20) & 0xfff;
	u32 n = (v >> 14) & 0x3f;
	u32 od1 = (v >> 11) & 0x7;
	u32 od0 = (v >> 8) & 0x7;
	u64 rate = (u64)EXT_RATE * m;

	if (!n)
		n = 1;
	if (!od1)
		od1 = 1;
	if (!od0)
		od0 = 1;

	return (ulong)(rate / n / od1 / od0);
}

static ulong t23_parent_rate(struct t23_cgu_priv *p, u32 cdr)
{
	switch ((cpm_r(p, cdr) & CDR_SRC_MASK) >> CDR_SRC_SHIFT) {
	case 1:
		return pll_rate(p, CPM_CPMPCR);	/* MPLL */
	default:
		return pll_rate(p, CPM_CPAPCR);	/* sclka ~ APLL */
	}
}

/* PCLK: SCLK_A or MPLL, as CPCCR selects for the AHB2 domain, over PDIV */
static ulong t23_pclk_rate(struct t23_cgu_priv *p)
{
	u32 cpccr = cpm_r(p, CPM_CPCCR);
	ulong parent;

	if (((cpccr >> 24) & 3) == 2)
		parent = pll_rate(p, CPM_CPMPCR);
	else if ((cpccr >> 30) == 1)
		parent = EXT_RATE;
	else
		parent = pll_rate(p, CPM_CPAPCR);

	return parent / (((cpccr >> 16) & 0xf) + 1);
}

static ulong t23_clk_get_rate(struct clk *clk)
{
	struct t23_cgu_priv *p = dev_get_priv(clk->dev);
	const struct t23_clk_desc *d;

	switch (clk->id) {
	case T23_CLK_EXCLK:
		return EXT_RATE;
	case T23_CLK_RTCLK:
		return RTC_RATE;
	case T23_CLK_APLL:
		return pll_rate(p, CPM_CPAPCR);
	case T23_CLK_MPLL:
		return pll_rate(p, CPM_CPMPCR);
	case T23_CLK_PCLK:
	case T23_CLK_SMB0:
	case T23_CLK_SMB1:
		return t23_pclk_rate(p);
	case T23_CLK_UART1:
		return EXT_RATE;	/* T23 UART is clocked from EXT */
	}

	if (clk->id >= T23_CLK_COUNT)
		return -EINVAL;

	d = &t23_clks[clk->id];
	if (!d->cdr)
		return EXT_RATE;

	return t23_parent_rate(p, d->cdr) /
	       ((cpm_r(p, d->cdr) & CDR_DIV_MASK) + 1);
}

/*
 * Rate of a CDR source-mux input, gated on the PLL lock bit so an
 * absent or idle PLL can never be selected as a clock source.
 */
static ulong t23_src_rate(struct t23_cgu_priv *p, u32 src)
{
	static const u16 pll_reg[] = {
		[CDR_SRC_SCLKA] = CPM_CPAPCR,
		[CDR_SRC_MPLL] = CPM_CPMPCR,
	};

	if (src >= ARRAY_SIZE(pll_reg))
		return 0;
	if (!(cpm_r(p, pll_reg[src]) & PLL_ON))
		return 0;

	return pll_rate(p, pll_reg[src]);
}

/* Program a CDR leaf: source mux + divider, one CE/BUSY sequence. */
static void t23_cdr_program(struct t23_cgu_priv *p,
			    const struct t23_clk_desc *d, u32 src, u32 div)
{
	u32 v = cpm_r(p, d->cdr);

	v &= ~(CDR_SRC_MASK | BIT(d->stop) | BIT(d->busy) | CDR_DIV_MASK);
	v |= (src << CDR_SRC_SHIFT) | BIT(d->ce) | (div - 1);
	cpm_w(p, d->cdr, v);

	while (cpm_r(p, d->cdr) & BIT(d->busy))
		;
	/* CE stays set - clearing it kills the clock on real silicon. */
}

static ulong t23_clk_set_rate(struct clk *clk, ulong rate)
{
	struct t23_cgu_priv *p = dev_get_priv(clk->dev);
	const struct t23_clk_desc *d;
	ulong parent;
	u32 src, div;

	if (clk->id >= T23_CLK_COUNT)
		return -EINVAL;

	d = &t23_clks[clk->id];
	if (!d->cdr || !rate)
		return -ENOSYS;

	src = CDR_SRC_MPLL;
	if (d->keep_src)
		src = (cpm_r(p, d->cdr) & CDR_SRC_MASK) >> CDR_SRC_SHIFT;
	parent = t23_src_rate(p, src);

	if (d->exact && (!parent || parent % rate)) {
		ulong r = t23_src_rate(p, CDR_SRC_SCLKA);

		if (r >= rate && !(r % rate)) {
			src = CDR_SRC_SCLKA;
			parent = r;
		}
	}

	if (!parent)
		return -ENODEV;

	div = DIV_ROUND_CLOSEST(parent, rate);
	if (!div)
		div = 1;
	if (div > 256)
		div = 256;
	if (d->exact && parent % rate)
		dev_warn(clk->dev,
			 "clk %lu: no exact divider, %lu Hz off target %lu Hz\n",
			 clk->id, parent / div, rate);

	t23_cdr_program(p, d, src, div);

	return parent / div;
}

static int t23_clk_set_parent(struct clk *clk, struct clk *parent)
{
	struct t23_cgu_priv *p = dev_get_priv(clk->dev);
	const struct t23_clk_desc *d;
	u32 src, div;

	if (clk->id >= T23_CLK_COUNT)
		return -EINVAL;

	d = &t23_clks[clk->id];
	if (!d->cdr)
		return -ENOSYS;

	switch (parent->id) {
	case T23_CLK_APLL:
	case T23_CLK_SCLKA:
		src = CDR_SRC_SCLKA;
		break;
	case T23_CLK_MPLL:
		src = CDR_SRC_MPLL;
		break;
	default:
		return -EINVAL;
	}

	if (!t23_src_rate(p, src))
		return -ENODEV;

	/* Keep the current divider; the consumer re-rates afterwards. */
	div = (cpm_r(p, d->cdr) & CDR_DIV_MASK) + 1;
	t23_cdr_program(p, d, src, div);

	return 0;
}

static int t23_clk_gate(struct clk *clk, bool enable)
{
	struct t23_cgu_priv *p = dev_get_priv(clk->dev);
	const struct t23_clk_desc *d;

	if (clk->id >= T23_CLK_COUNT)
		return -EINVAL;

	d = &t23_clks[clk->id];
	if (d->gate_reg == NO_GATE || !d->gate_reg)
		return 0;

	/* The CLKGR bit is set to DISABLE the clock. */
	if (enable)
		clrbits_le32(p->base + d->gate_reg, BIT(d->gate_bit));
	else
		setbits_le32(p->base + d->gate_reg, BIT(d->gate_bit));

	return 0;
}

static int t23_clk_enable(struct clk *clk)
{
	return t23_clk_gate(clk, true);
}

static int t23_clk_disable(struct clk *clk)
{
	return t23_clk_gate(clk, false);
}

static int t23_clk_of_xlate(struct clk *clk,
			    struct ofnode_phandle_args *args)
{
	if (args->args_count != 1)
		return -EINVAL;

	clk->id = args->args[0];
	return 0;
}

static const struct clk_ops t23_clk_ops = {
	.of_xlate = t23_clk_of_xlate,
	.get_rate = t23_clk_get_rate,
	.set_rate = t23_clk_set_rate,
	.set_parent = t23_clk_set_parent,
	.enable	  = t23_clk_enable,
	.disable  = t23_clk_disable,
};

static int t23_cgu_probe(struct udevice *dev)
{
	struct t23_cgu_priv *p = dev_get_priv(dev);

	p->base = (void __iomem *)T23_CPM_BASE;
	return 0;
}

static const struct udevice_id t23_cgu_ids[] = {
	{ .compatible = "ingenic,t23-cgu" },
	{ }
};

U_BOOT_DRIVER(ingenic_t23_cgu) = {
	.name		= "ingenic_t23_cgu",
	.id		= UCLASS_CLK,
	.of_match	= t23_cgu_ids,
	.probe		= t23_cgu_probe,
	.priv_auto	= sizeof(struct t23_cgu_priv),
	.ops		= &t23_clk_ops,
	.flags		= DM_FLAG_PRE_RELOC,
};
