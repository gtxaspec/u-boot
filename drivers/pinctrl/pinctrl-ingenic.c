// SPDX-License-Identifier: GPL-2.0+
/*
 * Ingenic XBurst pin controller + GPIO (XBurst1 T10-T33, XBurst2 A1).
 *
 * Mirrors the mainline Linux ingenic pinctrl binding so one device tree is
 * valid on both: an "ingenic,<soc>-pinctrl" node owning the 0x10010000
 * register block with gpio child banks. Consumers select a function with the
 * standard pinmux binding (a pin node with function/groups), applied via
 * pinctrl-generic.
 *
 * The GPIO/pinmux register engine is identical across all these SoCs; only the
 * pin map, the bank stride and the bias style differ. Each SoC selects a
 * struct ingenic_chip_info from its of_match .data, exactly like the mainline
 * Linux driver - SoCs with an identical map share one chip_info (the "classic"
 * XBurst1 parts T10..T31), while T32/T33, T40/T41 and A1 each have their own;
 * the pin arrays and group/function tables are shared by reference where the
 * maps coincide. Pin values are transcribed from each SoC's vendor U-Boot
 * gpio_func[] table and GPIO allocation datasheet (the boot-critical SFC/MSC0/
 * UART groups verified against vendor code, which is unambiguous about the
 * device-function number).
 *
 * Per-pin mode is four register pairs with set(S)/clear(C) aliases:
 *   INT  0 = device/GPIO, 1 = interrupt
 *   MSK  (INT=0) 1 = GPIO, 0 = device function
 *   PAT1/PAT0 select device function 0..3, or GPIO dir/level
 */

#include <dm.h>
#include <dm/device-internal.h>
#include <dm/lists.h>
#include <dm/pinctrl.h>
#include <dm/ofnode.h>
#include <asm/io.h>
#include <asm/gpio.h>
#include <errno.h>
#include <linux/bitops.h>

#define GPIO_PXPIN	0x00
#define GPIO_PXINTC	0x18
#define GPIO_PXMSK	0x20
#define GPIO_PXMSKS	0x24	/* -> GPIO */
#define GPIO_PXMSKC	0x28	/* -> device function */
#define GPIO_PXPAT1	0x30
#define GPIO_PXPAT1S	0x34
#define GPIO_PXPAT1C	0x38
#define GPIO_PXPAT0S	0x44
#define GPIO_PXPAT0C	0x48
/*
 * Bias comes in three layouts (chip_info.pull):
 *
 * SPLIT (T23, T31, T32/T33, T40/T41, A1): two 1-bit-per-pin enables, pull-up
 * (PUEN) and pull-down (PDEN), each with set/clear aliases at +4/+8.
 *
 * FIELD (T21, T30): the same offsets hold 2-bit fields instead, PXPEL for pins
 * 0-15 at 0x110 and PXPEH for pins 16-31 at 0x120 ("driver disabled state",
 * field n at bits 2n+1:2n): 0 = Hi-Z, 1 = pull-up, 2 = pull-down, 3 = repeater.
 * A 1-bit write through the set/clear aliases hits half a field.
 *
 * NONE (T10, T20): a single PXPEN at 0x60, whose polarity the vendor kernels
 * contradict, so bias is left alone. It must not be written as if it were the
 * 0x110 block: with the 0x100 bank stride 0x118 is the next bank's PXINTC.
 */
#define GPIO_PXPUENS	0x114	/* pull-up enable, set   */
#define GPIO_PXPUENC	0x118	/* pull-up enable, clear */
#define GPIO_PXPDENS	0x124	/* pull-down enable, set   */
#define GPIO_PXPDENC	0x128	/* pull-down enable, clear */
#define GPIO_PXPEL	0x110	/* FIELD: pins 0-15 */
#define GPIO_PXPEH	0x120	/* FIELD: pins 16-31 */
#define GPIO_PXPE_SET	0x04
#define GPIO_PXPE_CLR	0x08
#define PXPE_HIZ	0
#define PXPE_PULL_UP	1
#define PXPE_PULL_DOWN	2

/*
 * GPIO bank stride. The first-generation XBurst1 parts (T10/T20) space their
 * banks 0x100 apart; T21/T30 and every later SoC use 0x1000. The within-bank
 * register offsets above are identical across the whole family, so only this
 * stride differs (chip_info.bank_stride).
 */
#define BANK_STRIDE		0x1000	/* T21/T23/T30 and newer */
#define BANK_STRIDE_LEGACY	0x100	/* T10/T20 first-gen XBurst1 */
#define PINS_PER_BANK	32

enum ingenic_pull {
	INGENIC_PULL_NONE,
	INGENIC_PULL_FIELD,
	INGENIC_PULL_SPLIT,
};

enum ingenic_bias {
	INGENIC_BIAS_DISABLE,
	INGENIC_BIAS_PULL_UP,
	INGENIC_BIAS_PULL_DOWN,
};

struct ingenic_group {
	const char *name;
	const int *pins;
	unsigned int npins;
	u8 func;		/* device function 0..3 */
};

struct ingenic_function {
	const char *name;
	const char * const *groups;
	unsigned int ngroups;
};

#define GRP(nm, arr, fn) { nm, arr, ARRAY_SIZE(arr), fn }
#define FUNC(nm, arr)	 { nm, arr, ARRAY_SIZE(arr) }

/* Pin number = bank * 32 + offset (PA=0x00.., PB=0x20.., PC=0x40..). */

/* MSC0/SD = PB0..PB5, device function 0 (every SoC, A1 included). */
static const int txx_mmc0_1bit[]  = { 0x20, 0x21, 0x22 };
static const int txx_mmc0_4bit[]  = { 0x23, 0x24, 0x25 };
/*
 * GMAC RMII = PB6..PB14, device function 0 (T10-T33 "mac", T40/T41 "mac0").
 * Do NOT add PB15/PB16 despite the datasheet listing them as GMAC_RXD0/RXD1:
 * pins 60/61 are shared with PA25/PA26 (SFC_GPC/SFC_CE1) and must stay
 * GPIO-input while the SFC drives them, so muxing PB15/PB16 to GMAC contends
 * with the flash controller on boards using the wide SFC (T31/Z55) and breaks
 * RX (10 Mbit link, no DHCP). This PB6..PB14 set is the proven vendor map.
 */
static const int txx_mac_rmii[]	  = { 0x26, 0x27, 0x28, 0x29, 0x2a,
				      0x2b, 0x2c, 0x2d, 0x2e };
/*
 * UART0 = PB19/PB22, function 0 (T10..T31 and T41). TX and RX are three pins
 * apart, not adjacent: the vendor tables spell the mask 0x9 << 19, i.e. bits
 * 19 and 22. T32/T33, T40 and A1 route UART0 elsewhere and have their own.
 */
static const int txx_uart0_data[] = { 0x33, 0x36 };
/* UART1 console = PB23/PB24, function 0 (T10..T41; A1 puts it elsewhere). */
static const int txx_uart1_data[] = { 0x37, 0x38 };
/*
 * T23/T31 PWM outputs of TCU channels 0..3 = PB17, PB18 (function 0) and
 * PB27, PB28 (function 1), as the vendor kernels' pwm_pins tables have them.
 */
static const int t31_pwm0[]	  = { 0x31 };
static const int t31_pwm1[]	  = { 0x32 };
static const int t31_pwm2[]	  = { 0x3b };
static const int t31_pwm3[]	  = { 0x3c };
/* T32/T33 UART0 = PC8/PC9, function 0. */
static const int t32_uart0_data[] = { 0x48, 0x49 };
/* T40 UART0 = PC2/PC5, function 0 (again the 0x9 split mask, 0x9 << 2). */
static const int t40_uart0_data[] = { 0x42, 0x45 };
/* SFC0 4-wire = PA23,24,27,28 function 1 - the classic XBurst1 parts. */
static const int txx_sfc4_data[]  = { 0x17, 0x18, 0x1b, 0x1c };
/*
 * SFC0 6-wire = PA23..PA28. T32/T33 use device function 0; T40/T41 use
 * function 1 (vendor t40_gpio.c: GPIO_PORT_A, GPIO_FUNC_1, 0x3f << 23).
 */
static const int txx_sfc6_data[]  = { 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c };
/* T32 SFC1 = PC2..PC7 function 1 (parks the pins off the MSC0 lines). */
static const int t32_sfc1_data[]  = { 0x42, 0x43, 0x44, 0x45, 0x46, 0x47 };

/* A1 (XBurst2, banks PA..PE) has its own map. */
static const int a1_uart0_data[]  = { 0x52, 0x53 };		/* PC18, PC19 */
static const int a1_uart1_data[]  = { 0x46, 0x47 };		/* PC6, PC7   */
static const int a1_sfc_data[]	  = { 0x54, 0x55, 0x56,		/* PC20..PC25 */
				      0x57, 0x58, 0x59 };
static const int a1_mac0_data[]	  = {				/* PA0..PA14  */
	0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
	0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e,
};

/* ---- classic XBurst1: T10/T20/T21/T30 ------------------------------ */
static const struct ingenic_group txx_classic_groups[] = {
	GRP("mmc0-1bit",  txx_mmc0_1bit,  0),
	GRP("mmc0-4bit",  txx_mmc0_4bit,  0),
	GRP("sfc-data",	  txx_sfc4_data,  1),
	GRP("uart0-data", txx_uart0_data, 0),
	GRP("uart1-data", txx_uart1_data, 0),
	GRP("mac-rmii",	  txx_mac_rmii,	  0),
};
static const char * const txx_g_mmc0[]  = { "mmc0-1bit", "mmc0-4bit" };
static const char * const txx_g_sfc[]   = { "sfc-data" };
static const char * const txx_g_uart0[] = { "uart0-data" };
static const char * const txx_g_uart1[] = { "uart1-data" };
static const char * const txx_g_mac[]   = { "mac-rmii" };
static const struct ingenic_function txx_classic_functions[] = {
	FUNC("mmc0",  txx_g_mmc0),
	FUNC("sfc",   txx_g_sfc),
	FUNC("uart0", txx_g_uart0),
	FUNC("uart1", txx_g_uart1),
	FUNC("mac",   txx_g_mac),
};

/* ---- T23/T31: the classic set plus the I2C buses and PWM outputs --- */
static const int t31_i2c0_data[]  = { 0x0c, 0x0d };		/* PA12, PA13 */
static const int t31_i2c1_data_a[] = { 0x10, 0x11 };		/* PA16, PA17 */

/* The flash's third and fourth data lines */
static const int t31_sfc_quad[]	  = { 0x19, 0x1a };		/* PA25, PA26 */
static const int t23_sfc_quad[]	  = { 0x2f, 0x30 };		/* PB15, PB16 */

/* Sensor clock, and the parallel sensor port: D0..D9, PCLK, HSYNC, VSYNC */
static const int t31_cim_mclk[]	  = { 0x0f };			/* PA15 */
static const int t31_cim_dvp[]	  = { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05,
				      0x06, 0x07, 0x08, 0x09, 0x0e, 0x10,
				      0x11 };

/*
 * T31 MSC1 on port B, function 1: CLK, CMD and D0..D3 = PB8..PB11, PB13,
 * PB14 (the vendor kernel's "msc1-pB", 0x6f << 8). An SDIO Wi-Fi module on
 * MSC1 needs these pins without pulls before Linux, which muxes them but never
 * touches their bias: PB10 comes out of reset pulled down, and muxing alone
 * only drops pull-ups, so the pins_mmc1 state also sets bias-disable.
 */
static const int t31_mmc1_pb[]	  = { 0x28, 0x29, 0x2a, 0x2b, 0x2d, 0x2e };

static const struct ingenic_group t31_groups[] = {
	GRP("mmc0-1bit",  txx_mmc0_1bit,  0),
	GRP("mmc0-4bit",  txx_mmc0_4bit,  0),
	GRP("sfc-data",	  txx_sfc4_data,  1),
	GRP("uart0-data", txx_uart0_data, 0),
	GRP("uart1-data", txx_uart1_data, 0),
	GRP("mac-rmii",	  txx_mac_rmii,	  0),
	GRP("sfc-quad",	  t31_sfc_quad,	  1),
	GRP("sfc-quad-b", t23_sfc_quad,	  2),
	GRP("i2c0-data",  t31_i2c0_data,  1),
	GRP("i2c1-data-a", t31_i2c1_data_a, 2),
	GRP("cim-mclk",  t31_cim_mclk,   1),
	GRP("cim-dvp",	  t31_cim_dvp,	  1),
	GRP("mmc1-pb",	  t31_mmc1_pb,	  1),
	GRP("pwm0",	  t31_pwm0,	  0),
	GRP("pwm1",	  t31_pwm1,	  0),
	GRP("pwm2",	  t31_pwm2,	  1),
	GRP("pwm3",	  t31_pwm3,	  1),
};

static const char * const t31_g_sfc[]   = { "sfc-data", "sfc-quad",
					    "sfc-quad-b" };
static const char * const t31_g_i2c0[]  = { "i2c0-data" };
static const char * const t31_g_i2c1[]  = { "i2c1-data-a" };
static const char * const t31_g_cim[]   = { "cim-mclk", "cim-dvp" };
static const char * const t31_g_mmc1[]  = { "mmc1-pb" };
static const char * const t31_g_pwm0[]  = { "pwm0" };
static const char * const t31_g_pwm1[]  = { "pwm1" };
static const char * const t31_g_pwm2[]  = { "pwm2" };
static const char * const t31_g_pwm3[]  = { "pwm3" };
static const struct ingenic_function t31_functions[] = {
	FUNC("mmc0",  txx_g_mmc0),
	FUNC("sfc",   t31_g_sfc),
	FUNC("uart0", txx_g_uart0),
	FUNC("uart1", txx_g_uart1),
	FUNC("mac",   txx_g_mac),
	FUNC("i2c0",  t31_g_i2c0),
	FUNC("i2c1",  t31_g_i2c1),
	FUNC("cim",   t31_g_cim),
	FUNC("mmc1",  t31_g_mmc1),
	FUNC("pwm0",  t31_g_pwm0),
	FUNC("pwm1",  t31_g_pwm1),
	FUNC("pwm2",  t31_g_pwm2),
	FUNC("pwm3",  t31_g_pwm3),
};

/* ---- T30: the classic set plus I2C0 and the image sensor ------------ */
static const struct ingenic_group t30_groups[] = {
	GRP("mmc0-1bit",  txx_mmc0_1bit,  0),
	GRP("mmc0-4bit",  txx_mmc0_4bit,  0),
	GRP("sfc-data",	  txx_sfc4_data,  1),
	GRP("uart0-data", txx_uart0_data, 0),
	GRP("uart1-data", txx_uart1_data, 0),
	GRP("mac-rmii",	  txx_mac_rmii,	  0),
	GRP("i2c0-data",  t31_i2c0_data,  1),
	GRP("cim-mclk",	  t31_cim_mclk,	  1),
	GRP("cim-dvp",	  t31_cim_dvp,	  1),
};
static const struct ingenic_function t30_functions[] = {
	FUNC("mmc0",  txx_g_mmc0),
	FUNC("sfc",   txx_g_sfc),
	FUNC("uart0", txx_g_uart0),
	FUNC("uart1", txx_g_uart1),
	FUNC("mac",   txx_g_mac),
	FUNC("i2c0",  t31_g_i2c0),
	FUNC("cim",   t31_g_cim),
};

/* ---- T32/T33: 6-wire SFC0 (func 0) plus the SFC1 park group --------- */
static const struct ingenic_group t32_groups[] = {
	GRP("mmc0-1bit",  txx_mmc0_1bit,  0),
	GRP("mmc0-4bit",  txx_mmc0_4bit,  0),
	GRP("sfc-data",	  txx_sfc6_data,  0),
	GRP("sfc1-data",  t32_sfc1_data,  1),
	GRP("uart0-data", t32_uart0_data, 0),
	GRP("uart1-data", txx_uart1_data, 0),
	GRP("mac-rmii",	  txx_mac_rmii,	  0),
};
static const char * const t32_g_sfc1[]  = { "sfc1-data" };
static const char * const t32_g_uart0[] = { "uart0-data" };
static const struct ingenic_function t32_functions[] = {
	FUNC("mmc0",  txx_g_mmc0),
	FUNC("sfc",   txx_g_sfc),
	FUNC("sfc1",  t32_g_sfc1),
	FUNC("uart0", t32_g_uart0),
	FUNC("uart1", txx_g_uart1),
	FUNC("mac",   txx_g_mac),
};

/*
 * ---- T40/T41: 6-wire SFC0 (func 1), mac0, uart0/uart1 ---------------
 * T40 and T41 agree on everything here except UART0, which T40 puts on
 * PC2/PC5 and T41 on PB19/PB22, so they cannot share one group table.
 */
static const struct ingenic_group t40_groups[] = {
	GRP("mmc0-1bit",  txx_mmc0_1bit,  0),
	GRP("mmc0-4bit",  txx_mmc0_4bit,  0),
	GRP("sfc-data",	  txx_sfc6_data,  1),
	GRP("uart0-data", t40_uart0_data, 0),
	GRP("uart1-data", txx_uart1_data, 0),
	GRP("mac0-data",  txx_mac_rmii,	  0),
};
static const struct ingenic_group t41_groups[] = {
	GRP("mmc0-1bit",  txx_mmc0_1bit,  0),
	GRP("mmc0-4bit",  txx_mmc0_4bit,  0),
	GRP("sfc-data",	  txx_sfc6_data,  1),
	GRP("uart0-data", txx_uart0_data, 0),
	GRP("uart1-data", txx_uart1_data, 0),
	GRP("mac0-data",  txx_mac_rmii,	  0),
};
static const char * const t40_g_uart0[] = { "uart0-data" };
static const char * const t40_g_mac0[]  = { "mac0-data" };
static const struct ingenic_function t40_functions[] = {
	FUNC("mmc0",  txx_g_mmc0),
	FUNC("sfc",   txx_g_sfc),
	FUNC("uart0", t40_g_uart0),
	FUNC("uart1", txx_g_uart1),
	FUNC("mac0",  t40_g_mac0),
};

/* ---- A1 (XBurst2) ------------------------------------------------- */
static const struct ingenic_group a1_groups[] = {
	GRP("sfc-data",	  a1_sfc_data,	 0),
	GRP("uart0-data", a1_uart0_data, 0),
	GRP("uart1-data", a1_uart1_data, 0),
	GRP("mac0-data",  a1_mac0_data,	 0),
	GRP("mmc0-1bit",  txx_mmc0_1bit, 0),
	GRP("mmc0-4bit",  txx_mmc0_4bit, 0),
};
static const char * const a1_g_sfc[]   = { "sfc-data" };
static const char * const a1_g_uart0[] = { "uart0-data" };
static const char * const a1_g_uart1[] = { "uart1-data" };
static const char * const a1_g_mac0[]  = { "mac0-data" };
static const struct ingenic_function a1_functions[] = {
	FUNC("sfc",   a1_g_sfc),
	FUNC("uart0", a1_g_uart0),
	FUNC("uart1", a1_g_uart1),
	FUNC("mac0",  a1_g_mac0),
	FUNC("mmc0",  txx_g_mmc0),
};

/*
 * Package balls that carry two GPIO lines: both lines drive the ball, so
 * the datasheet requires the one a board does not use to be a GPIO input.
 * Only some packages of a SoC share them; chip_info.shared_balls tells.
 */
struct ingenic_shared_pin {
	u8 pin;		/* the board's GPIO line */
	u8 partner;	/* the SFC line released in its favour */
};

/* T31ZX/ZL package pin 60 = PB15 + PA26, pin 61 = PB16 + PA25. */
static const struct ingenic_shared_pin t31_shared_pins[] = {
	{ .pin = 0x2f, .partner = 0x1a },
	{ .pin = 0x30, .partner = 0x19 },
};

/* eFUSE SoC sub-type, upper half: 0x5555 = T31ZL, 0x6666 = T31ZX. */
#define T31_SUBTYPE_REG		0xb3540238

static bool t31_shared_balls(void)
{
	u32 type = readl((void __iomem *)T31_SUBTYPE_REG) >> 16;

	return type == 0x5555 || type == 0x6666;
}

/*
 * Per-SoC chip info, selected from the of_match .data. Identical SoCs share
 * a chip_info; the classic XBurst1 parts share txx_classic_*, differing only
 * in bank stride (T10/T20) and pull layout.
 */
struct ingenic_chip_info {
	const struct ingenic_group	*groups;
	unsigned int			 ngroups;
	const struct ingenic_function	*functions;
	unsigned int			 nfunctions;
	u32				 bank_stride;
	enum ingenic_pull		 pull;
	const struct ingenic_shared_pin	*shared;
	unsigned int			 nshared;
	bool				(*shared_balls)(void);
};

static const struct ingenic_chip_info t10_chip_info = {		/* T10/T20 */
	.groups = txx_classic_groups, .ngroups = ARRAY_SIZE(txx_classic_groups),
	.functions = txx_classic_functions,
	.nfunctions = ARRAY_SIZE(txx_classic_functions),
	.bank_stride = BANK_STRIDE_LEGACY, .pull = INGENIC_PULL_NONE,
};
static const struct ingenic_chip_info t21_chip_info = {		/* T21 */
	.groups = txx_classic_groups, .ngroups = ARRAY_SIZE(txx_classic_groups),
	.functions = txx_classic_functions,
	.nfunctions = ARRAY_SIZE(txx_classic_functions),
	.bank_stride = BANK_STRIDE, .pull = INGENIC_PULL_FIELD,
};
static const struct ingenic_chip_info t30_chip_info = {		/* T30 */
	.groups = t30_groups, .ngroups = ARRAY_SIZE(t30_groups),
	.functions = t30_functions, .nfunctions = ARRAY_SIZE(t30_functions),
	.bank_stride = BANK_STRIDE, .pull = INGENIC_PULL_FIELD,
};
static const struct ingenic_chip_info t23_chip_info = {		/* T23 */
	.groups = t31_groups, .ngroups = ARRAY_SIZE(t31_groups),
	.functions = t31_functions, .nfunctions = ARRAY_SIZE(t31_functions),
	.bank_stride = BANK_STRIDE, .pull = INGENIC_PULL_SPLIT,
};
static const struct ingenic_chip_info t31_chip_info = {		/* T31 */
	.groups = t31_groups, .ngroups = ARRAY_SIZE(t31_groups),
	.functions = t31_functions, .nfunctions = ARRAY_SIZE(t31_functions),
	.bank_stride = BANK_STRIDE, .pull = INGENIC_PULL_SPLIT,
	.shared = t31_shared_pins, .nshared = ARRAY_SIZE(t31_shared_pins),
	.shared_balls = t31_shared_balls,
};
static const struct ingenic_chip_info t32_chip_info = {		/* T32/T33 */
	.groups = t32_groups, .ngroups = ARRAY_SIZE(t32_groups),
	.functions = t32_functions, .nfunctions = ARRAY_SIZE(t32_functions),
	.bank_stride = BANK_STRIDE, .pull = INGENIC_PULL_SPLIT,
};
static const struct ingenic_chip_info t40_chip_info = {		/* T40 */
	.groups = t40_groups, .ngroups = ARRAY_SIZE(t40_groups),
	.functions = t40_functions, .nfunctions = ARRAY_SIZE(t40_functions),
	.bank_stride = BANK_STRIDE, .pull = INGENIC_PULL_SPLIT,
};
static const struct ingenic_chip_info t41_chip_info = {		/* T41 */
	.groups = t41_groups, .ngroups = ARRAY_SIZE(t41_groups),
	.functions = t40_functions, .nfunctions = ARRAY_SIZE(t40_functions),
	.bank_stride = BANK_STRIDE, .pull = INGENIC_PULL_SPLIT,
};
static const struct ingenic_chip_info a1_chip_info = {		/* A1 */
	.groups = a1_groups, .ngroups = ARRAY_SIZE(a1_groups),
	.functions = a1_functions, .nfunctions = ARRAY_SIZE(a1_functions),
	.bank_stride = BANK_STRIDE, .pull = INGENIC_PULL_SPLIT,
};

struct ingenic_pinctrl_priv {
	void __iomem			*base;
	u32				 bank_stride;
	enum ingenic_pull		 pull;
	const struct ingenic_group	*groups;
	unsigned int			 ngroups;
	const struct ingenic_function	*functions;
	unsigned int			 nfunctions;
};

static int ingenic_get_groups_count(struct udevice *dev)
{
	return ((struct ingenic_pinctrl_priv *)dev_get_priv(dev))->ngroups;
}

static const char *ingenic_get_group_name(struct udevice *dev, unsigned int sel)
{
	return ((struct ingenic_pinctrl_priv *)dev_get_priv(dev))->groups[sel].name;
}

static int ingenic_get_functions_count(struct udevice *dev)
{
	return ((struct ingenic_pinctrl_priv *)dev_get_priv(dev))->nfunctions;
}

static const char *ingenic_get_function_name(struct udevice *dev,
					     unsigned int sel)
{
	return ((struct ingenic_pinctrl_priv *)dev_get_priv(dev))->functions[sel].name;
}

static void ingenic_set_bias(void __iomem *r, enum ingenic_pull pull,
			     unsigned int off, enum ingenic_bias bias)
{
	u32 bit = BIT(off);

	if (pull == INGENIC_PULL_SPLIT) {
		if (bias != INGENIC_BIAS_PULL_DOWN)
			writel(bit, r + GPIO_PXPDENC);
		if (bias != INGENIC_BIAS_PULL_UP)
			writel(bit, r + GPIO_PXPUENC);
		if (bias == INGENIC_BIAS_PULL_UP)
			writel(bit, r + GPIO_PXPUENS);
		else if (bias == INGENIC_BIAS_PULL_DOWN)
			writel(bit, r + GPIO_PXPDENS);
	} else if (pull == INGENIC_PULL_FIELD) {
		void __iomem *pe = r + (off < 16 ? GPIO_PXPEL : GPIO_PXPEH);
		unsigned int shift = 2 * (off % 16);

		writel(3 << shift, pe + GPIO_PXPE_CLR);
		if (bias == INGENIC_BIAS_PULL_UP)
			writel(PXPE_PULL_UP << shift, pe + GPIO_PXPE_SET);
		else if (bias == INGENIC_BIAS_PULL_DOWN)
			writel(PXPE_PULL_DOWN << shift, pe + GPIO_PXPE_SET);
	}
}

/* Mux default: drop a pull-up, leave a pull-down alone (as the vendor does). */
static void ingenic_pull_up_off(void __iomem *r, enum ingenic_pull pull,
				unsigned int off)
{
	if (pull == INGENIC_PULL_SPLIT) {
		writel(BIT(off), r + GPIO_PXPUENC);
	} else if (pull == INGENIC_PULL_FIELD) {
		u32 pe = readl(r + (off < 16 ? GPIO_PXPEL : GPIO_PXPEH));

		if (((pe >> (2 * (off % 16))) & 3) == PXPE_PULL_UP)
			ingenic_set_bias(r, pull, off, INGENIC_BIAS_DISABLE);
	}
}

static void ingenic_set_pin_fn(struct ingenic_pinctrl_priv *p, int pin, u8 func)
{
	void __iomem *r = p->base + (pin / PINS_PER_BANK) * p->bank_stride;
	u32 bit = BIT(pin % PINS_PER_BANK);

	writel(bit, r + GPIO_PXINTC);				/* not irq */
	writel(bit, r + GPIO_PXMSKC);				/* device fn */
	writel(bit, r + ((func & 2) ? GPIO_PXPAT1S : GPIO_PXPAT1C));
	writel(bit, r + ((func & 1) ? GPIO_PXPAT0S : GPIO_PXPAT0C));
	ingenic_pull_up_off(r, p->pull, pin % PINS_PER_BANK);
}

/* GPIO input with the pulls off. */
static void ingenic_release_pin(struct ingenic_pinctrl_priv *p, int pin)
{
	void __iomem *r = p->base + (pin / PINS_PER_BANK) * p->bank_stride;
	u32 bit = BIT(pin % PINS_PER_BANK);

	writel(bit, r + GPIO_PXINTC);
	writel(bit, r + GPIO_PXMSKS);
	writel(bit, r + GPIO_PXPAT1S);
	ingenic_set_bias(r, p->pull, pin % PINS_PER_BANK, INGENIC_BIAS_DISABLE);
}

static int ingenic_pinmux_group_set(struct udevice *dev, unsigned int group,
				    unsigned int func)
{
	struct ingenic_pinctrl_priv *p = dev_get_priv(dev);
	const struct ingenic_group *g = &p->groups[group];
	unsigned int i;

	for (i = 0; i < g->npins; i++)
		ingenic_set_pin_fn(p, g->pins[i], g->func);

	return 0;
}

static const struct pinconf_param ingenic_pinconf_params[] = {
	{ "bias-disable",	PIN_CONFIG_BIAS_DISABLE,	0 },
	{ "bias-pull-up",	PIN_CONFIG_BIAS_PULL_UP,	1 },
	{ "bias-pull-down",	PIN_CONFIG_BIAS_PULL_DOWN,	1 },
};

/* Bias is applied in property order: bias-* must follow function/groups. */
static int ingenic_pinconf_group_set(struct udevice *dev, unsigned int group,
				     unsigned int param, unsigned int arg)
{
	struct ingenic_pinctrl_priv *p = dev_get_priv(dev);
	const struct ingenic_group *g = &p->groups[group];
	enum ingenic_bias bias;
	unsigned int i;

	switch (param) {
	case PIN_CONFIG_BIAS_DISABLE:
		bias = INGENIC_BIAS_DISABLE;
		break;
	case PIN_CONFIG_BIAS_PULL_UP:
		bias = INGENIC_BIAS_PULL_UP;
		break;
	case PIN_CONFIG_BIAS_PULL_DOWN:
		bias = INGENIC_BIAS_PULL_DOWN;
		break;
	default:
		return -EINVAL;
	}

	for (i = 0; i < g->npins; i++)
		ingenic_set_bias(p->base + (g->pins[i] / PINS_PER_BANK) *
				 p->bank_stride, p->pull,
				 g->pins[i] % PINS_PER_BANK, bias);

	return 0;
}

static const struct pinctrl_ops ingenic_pinctrl_ops = {
	.get_groups_count	= ingenic_get_groups_count,
	.get_group_name		= ingenic_get_group_name,
	.get_functions_count	= ingenic_get_functions_count,
	.get_function_name	= ingenic_get_function_name,
	.pinmux_group_set	= ingenic_pinmux_group_set,
	.pinconf_num_params	= ARRAY_SIZE(ingenic_pinconf_params),
	.pinconf_params		= ingenic_pinconf_params,
	.pinconf_group_set	= ingenic_pinconf_group_set,
	.set_state		= pinctrl_generic_set_state,
};

static int ingenic_pinctrl_bind(struct udevice *dev)
{
	/* Bind the GPIO bank children (gpio@0..3). */
	return dm_scan_fdt_dev(dev);
}

static int ingenic_pinctrl_probe(struct udevice *dev)
{
	struct ingenic_pinctrl_priv *p = dev_get_priv(dev);
	const struct ingenic_chip_info *c =
		(const struct ingenic_chip_info *)dev_get_driver_data(dev);

	p->base = dev_remap_addr(dev);
	if (!p->base || !c)
		return -EINVAL;

	p->groups	= c->groups;
	p->ngroups	= c->ngroups;
	p->functions	= c->functions;
	p->nfunctions	= c->nfunctions;
	p->bank_stride	= c->bank_stride;
	p->pull		= c->pull;

	/*
	 * The bootrom leaves the SFC side of a shared ball in its SFC
	 * function, which holds the ball against the board's GPIO. The SPL
	 * and U-Boot drive the SFC 4-wire and never need it; Linux re-muxes
	 * it if it runs the flash wider.
	 */
	if (c->shared_balls && c->shared_balls()) {
		unsigned int i;

		for (i = 0; i < c->nshared; i++)
			ingenic_release_pin(p, c->shared[i].partner);
	}

	return 0;
}

static const struct udevice_id ingenic_pinctrl_ids[] = {
	{ .compatible = "ingenic,t10-pinctrl", .data = (ulong)&t10_chip_info },
	{ .compatible = "ingenic,t20-pinctrl", .data = (ulong)&t10_chip_info },
	{ .compatible = "ingenic,t21-pinctrl", .data = (ulong)&t21_chip_info },
	{ .compatible = "ingenic,t30-pinctrl", .data = (ulong)&t30_chip_info },
	{ .compatible = "ingenic,t23-pinctrl", .data = (ulong)&t23_chip_info },
	{ .compatible = "ingenic,t31-pinctrl", .data = (ulong)&t31_chip_info },
	{ .compatible = "ingenic,t32-pinctrl", .data = (ulong)&t32_chip_info },
	{ .compatible = "ingenic,t33-pinctrl", .data = (ulong)&t32_chip_info },
	{ .compatible = "ingenic,t40-pinctrl", .data = (ulong)&t40_chip_info },
	{ .compatible = "ingenic,t41-pinctrl", .data = (ulong)&t41_chip_info },
	{ .compatible = "ingenic,a1-pinctrl",  .data = (ulong)&a1_chip_info },
	{ }
};

U_BOOT_DRIVER(ingenic_pinctrl) = {
	.name		= "ingenic_pinctrl",
	.id		= UCLASS_PINCTRL,
	.of_match	= ingenic_pinctrl_ids,
	.bind		= ingenic_pinctrl_bind,
	.probe		= ingenic_pinctrl_probe,
	.priv_auto	= sizeof(struct ingenic_pinctrl_priv),
	.ops		= &ingenic_pinctrl_ops,
};

/* ---- GPIO bank child (PA..PD) ---------------------------------- */

struct ingenic_gpio_priv {
	void __iomem	*regs;
	char		bank_name[4];
	enum ingenic_pull pull;
};

static int ingenic_gpio_direction_input(struct udevice *dev, unsigned int off)
{
	struct ingenic_gpio_priv *priv = dev_get_priv(dev);
	u32 bit = BIT(off);

	writel(bit, priv->regs + GPIO_PXINTC);
	writel(bit, priv->regs + GPIO_PXMSKS);
	writel(bit, priv->regs + GPIO_PXPAT1S);
	return 0;
}

static int ingenic_gpio_direction_output(struct udevice *dev, unsigned int off,
					 int value)
{
	struct ingenic_gpio_priv *priv = dev_get_priv(dev);
	u32 bit = BIT(off);

	/* Level first, so the pin never drives the old one as an output. */
	writel(bit, priv->regs + (value ? GPIO_PXPAT0S : GPIO_PXPAT0C));
	writel(bit, priv->regs + GPIO_PXINTC);
	writel(bit, priv->regs + GPIO_PXMSKS);
	writel(bit, priv->regs + GPIO_PXPAT1C);
	return 0;
}

static int ingenic_gpio_get_value(struct udevice *dev, unsigned int off)
{
	struct ingenic_gpio_priv *priv = dev_get_priv(dev);

	return !!(readl(priv->regs + GPIO_PXPIN) & BIT(off));
}

static int ingenic_gpio_set_value(struct udevice *dev, unsigned int off,
				  int value)
{
	struct ingenic_gpio_priv *priv = dev_get_priv(dev);

	writel(BIT(off), priv->regs +
	       (value ? GPIO_PXPAT0S : GPIO_PXPAT0C));
	return 0;
}

static int ingenic_gpio_get_function(struct udevice *dev, unsigned int off)
{
	struct ingenic_gpio_priv *priv = dev_get_priv(dev);
	u32 bit = BIT(off);

	if (!(readl(priv->regs + GPIO_PXMSK) & bit))
		return GPIOF_FUNC;
	if (readl(priv->regs + GPIO_PXPAT1) & bit)
		return GPIOF_INPUT;
	return GPIOF_OUTPUT;
}

/*
 * Apply consumer/DT GPIOD_ flags in one shot: direction (mirrors the
 * direction_* ops) plus bias. The uclass folds active-low into
 * GPIOD_IS_OUT_ACTIVE, so the output level is read straight from it. Bias is
 * only touched on SoCs with a wired pull layout; a request carrying neither
 * pull flag leaves the bias untouched, so a plain "gpio input" keeps its
 * power-on bias.
 */
static int ingenic_gpio_set_flags(struct udevice *dev, unsigned int off,
				  ulong flags)
{
	struct ingenic_gpio_priv *priv = dev_get_priv(dev);
	u32 bit = BIT(off);

	if (flags & GPIOD_IS_OUT) {
		writel(bit, priv->regs + ((flags & GPIOD_IS_OUT_ACTIVE) ?
					  GPIO_PXPAT0S : GPIO_PXPAT0C));
		writel(bit, priv->regs + GPIO_PXINTC);
		writel(bit, priv->regs + GPIO_PXMSKS);
		writel(bit, priv->regs + GPIO_PXPAT1C);
	} else if (flags & GPIOD_IS_IN) {
		writel(bit, priv->regs + GPIO_PXINTC);
		writel(bit, priv->regs + GPIO_PXMSKS);
		writel(bit, priv->regs + GPIO_PXPAT1S);
	}

	if (flags & GPIOD_PULL_UP)
		ingenic_set_bias(priv->regs, priv->pull, off,
				 INGENIC_BIAS_PULL_UP);
	else if (flags & GPIOD_PULL_DOWN)
		ingenic_set_bias(priv->regs, priv->pull, off,
				 INGENIC_BIAS_PULL_DOWN);

	return 0;
}

static const struct dm_gpio_ops ingenic_gpio_ops = {
	.direction_input	= ingenic_gpio_direction_input,
	.direction_output	= ingenic_gpio_direction_output,
	.get_value		= ingenic_gpio_get_value,
	.set_value		= ingenic_gpio_set_value,
	.get_function		= ingenic_gpio_get_function,
	.set_flags		= ingenic_gpio_set_flags,
};

static int ingenic_gpio_probe(struct udevice *dev)
{
	struct ingenic_gpio_priv *priv = dev_get_priv(dev);
	struct gpio_dev_priv *uc_priv = dev_get_uclass_priv(dev);
	struct ingenic_pinctrl_priv *pc = dev_get_priv(dev->parent);
	u32 bank = dev_read_addr(dev);

	priv->regs = pc->base + bank * pc->bank_stride;
	priv->pull = pc->pull;
	priv->bank_name[0] = 'P';
	priv->bank_name[1] = 'A' + bank;
	priv->bank_name[2] = '\0';
	uc_priv->bank_name = priv->bank_name;
	uc_priv->gpio_count = PINS_PER_BANK;
	return 0;
}

static const struct udevice_id ingenic_gpio_ids[] = {
	{ .compatible = "ingenic,a1-gpio" },
	{ .compatible = "ingenic,t40-gpio" },
	{ .compatible = "ingenic,t10-gpio" },
	{ .compatible = "ingenic,t20-gpio" },
	{ .compatible = "ingenic,t21-gpio" },
	{ .compatible = "ingenic,t23-gpio" },
	{ .compatible = "ingenic,t30-gpio" },
	{ .compatible = "ingenic,t31-gpio" },
	{ .compatible = "ingenic,t32-gpio" },
	{ .compatible = "ingenic,t33-gpio" },
	{ .compatible = "ingenic,t41-gpio" },
	{ }
};

U_BOOT_DRIVER(ingenic_gpio) = {
	.name		= "ingenic_gpio",
	.id		= UCLASS_GPIO,
	.of_match	= ingenic_gpio_ids,
	.ops		= &ingenic_gpio_ops,
	.probe		= ingenic_gpio_probe,
	.priv_auto	= sizeof(struct ingenic_gpio_priv),
};
