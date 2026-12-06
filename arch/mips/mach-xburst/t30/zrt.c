// SPDX-License-Identifier: GPL-2.0+
/*
 * Ingenic T30: what the Zeratul falcon boot does in place of U-Boot proper.
 *
 * A falcon boot never reaches U-Boot proper, which on the vendor and
 * Thingino trees starts the VPLL and EPLL and applies gpio_default from the
 * environment. The Linux 3.10 clock tree of the T30 expects both PLLs
 * running (the image sensor clock cgu_cim hangs off the EPLL), and the
 * boards expect their IR-cut and LED pins set early.
 */

#include <asm/io.h>
#include <mach/t30.h>
#include <mach/zrt.h>

/*
 * Thingino gpio_default syntax: the GPIO number followed by o (output
 * low), O (output high) or i (input), e.g. "72O 73O 89o 10i".
 */
static void t30_zrt_gpio_default(const char *p)
{
	while (*p) {
		unsigned int n = 0, port, bit;
		void __iomem *g = (void __iomem *)GPIO_BASE;
		char mode;

		while (*p == ' ')
			p++;
		if (*p < '0' || *p > '9')
			break;
		while (*p >= '0' && *p <= '9')
			n = n * 10 + (*p++ - '0');
		mode = *p ? *p++ : 'i';
		while (*p && *p != ' ')
			p++;
		port = n / 32;
		bit = BIT(n % 32);
		if (port > 3)
			continue;
		writel(bit, g + GPIO_PXINTC(port));
		writel(bit, g + GPIO_PXMSKS(port));
		if (mode == 'o' || mode == 'O') {
			writel(bit, g + (mode == 'O' ? GPIO_PXPAT0S(port) :
						       GPIO_PXPAT0C(port)));
			writel(bit, g + GPIO_PXPAT1C(port));
		} else {
			writel(bit, g + GPIO_PXPAT1S(port));
		}
	}
}

void xburst_zrt_spl_init(void)
{
	t30_zrt_gpio_default(CONFIG_XBURST_ZRT_GPIO_DEFAULT);
}

bool xburst_zrt_flash_slower(void)
{
	static bool done;

	if (done || CONFIG_XBURST_T30_SSI_RATE <= T30_SSI_RATE_VENDOR)
		return false;
	done = true;
	t30_spl_sfc_slow();
	return true;
}

void xburst_zrt_prepare_for_linux(void)
{
	t30_pll_start(CPM_CPVPCR, CONFIG_XBURST_ZRT_T30_VPLL);
	t30_pll_start(CPM_CPEPCR, CONFIG_XBURST_ZRT_T30_EPLL);
	t30_spl_linux_cached();
}
