// SPDX-License-Identifier: GPL-2.0+
/*
 * Minimal Ingenic T30 SPL UART (UART1 console)
 *
 * Faithful transliteration of the vendor jz_serial driver; the
 * sequence is XBurst1-generic and the T30 console is UART1 on
 * PB23 TX / PB24 RX, same as T31/T23 (CONFIG_SYS_UART_INDEX=1;
 * controller step 0x1000). The UART is clocked from the 24 MHz
 * EXTAL before pll_init(); full U-Boot uses the DM ns16550 driver.
 *
 * Copyright (c) 2019 Ingenic Semiconductor Co.,Ltd
 */

#include <asm/io.h>
#include <linux/bitops.h>
#include <mach/t30.h>
#include <mach/gpio-pull.h>

/* jz_uart byte registers, 4-byte stride (see vendor asm/jz_uart.h) */
#define U_THR_DLL	0x00
#define U_IER_DLH	0x04
#define U_FCR		0x08
#define U_LCR		0x0c
#define U_LSR		0x14
#define U_ISR		0x20

#define FCR_FE		BIT(0)	/* FIFO enable */
#define FCR_RFLS	BIT(1)	/* flush RX FIFO */
#define FCR_TFLS	BIT(2)	/* flush TX FIFO */
#define FCR_UUE		BIT(4)	/* UART unit enable */
#define LCR_WLEN_8	(3 << 0)
#define LCR_STOP_1	(0 << 2)
#define LCR_DLAB	BIT(7)
#define LSR_TDRQ	BIT(5)	/* TX FIFO half-empty */
#define LSR_TEMT	BIT(6)	/* TX FIFO + shift reg empty */
#define SIRCR_TSIRE	BIT(0)	/* 1: TX in IrDA mode */
#define SIRCR_RSIRE	BIT(1)	/* 1: RX in IrDA mode */

#define T30_UART_CLK	24000000	/* EXTAL feeds the baud generator */
#define T30_UART_BAUD	115200

/* UART1: PB23 TX + PB24 RX; UART0: PB19 RX + PB22 TX; both function 0 */
#define CON_UART0	IS_ENABLED(CONFIG_XBURST_T30_CONSOLE_UART0)
#define CON_BASE	(CON_UART0 ? UART0_BASE : UART1_BASE)
#define CON_PINS	(CON_UART0 ? BIT(19) | BIT(22) : BIT(23) | BIT(24))

static void u_wb(u8 v, unsigned int off)
{
	writeb(v, (void __iomem *)(CON_BASE + off));
}

static u8 u_rb(unsigned int off)
{
	return readb((void __iomem *)(CON_BASE + off));
}

/*
 * Mux the console UART pins to device function 0. GPIO port
 * stride is 0x1000, so port B is at GPIO_BASE + 0x1000. Vendor
 * gpio_set_func() FUNC_0: clear INT, MASK, PAT1, PAT0 and disable
 * pulls; without it the pads are not routed (silent on silicon).
 */
#define GPIO_PORTB_BASE	0xb0011000	/* 0xb0010000 + port B (1) * 0x1000 */
#define G_PXINTC	0x18
#define G_PXMSKC	0x28
#define G_PXPAT1C	0x38
#define G_PXPAT0C	0x48

static void t30_con_pinmux(void)
{
	void __iomem *b = (void __iomem *)GPIO_PORTB_BASE;

	writel(CON_PINS, b + G_PXINTC);
	writel(CON_PINS, b + G_PXMSKC);
	writel(CON_PINS, b + G_PXPAT1C);
	writel(CON_PINS, b + G_PXPAT0C);
	xburst_gpio_pull_off_field(b, CON_PINS);
}

void t30_spl_serial_init(void)
{
	unsigned int div = T30_UART_CLK / 16 / T30_UART_BAUD;
	u8 lcr;

	t30_con_pinmux();

	u_wb(0, U_IER_DLH);				/* disable interrupts */
	u_wb((u8)~FCR_UUE, U_FCR);			/* disable UART unit */
	u_wb((u8)~(SIRCR_RSIRE | SIRCR_TSIRE), U_ISR);	/* UART mode, not SIR */
	u_wb(LCR_WLEN_8 | LCR_STOP_1, U_LCR);		/* 8N1 */

	lcr = u_rb(U_LCR) | LCR_DLAB;
	u_wb(lcr, U_LCR);
	u_wb((div >> 8) & 0xff, U_IER_DLH);		/* divisor latch high */
	u_wb(div & 0xff, U_THR_DLL);			/* divisor latch low */
	lcr &= ~LCR_DLAB;
	u_wb(lcr, U_LCR);

	/* enable UART unit, enable + flush FIFOs */
	u_wb(FCR_UUE | FCR_FE | FCR_TFLS | FCR_RFLS, U_FCR);
}

void t30_spl_putc(char c)
{
	if (c == '\n')
		t30_spl_putc('\r');
	u_wb((u8)c, U_THR_DLL);
	while ((u_rb(U_LSR) & (LSR_TDRQ | LSR_TEMT)) != (LSR_TDRQ | LSR_TEMT))
		;
}

void t30_spl_puts(const char *s)
{
	while (*s)
		t30_spl_putc(*s++);
}
