// SPDX-License-Identifier: GPL-2.0+
/*
 * Ingenic Zeratul fast start (T31, T23): get the image sensor and the SoC's
 * RISC-V core going before the kernel is loaded.
 *
 * The core runs a firmware from the tag that programs the sensor and lets
 * exposure and white balance settle while Linux boots. The loader powers the
 * sensor, reads the ambient light, picks day or night and a first exposure
 * from the tag's table, leaves all of it in a block of RAM that the firmware
 * and the kernel's ISP driver both read, and releases the core. A tag without
 * firmware has the loader program the sensor itself.
 *
 * This runs in SPL too, which has no GPIO, clock or ADC drivers: registers
 * are written directly.
 */

#include <dm.h>
#include <log.h>
#include <mapmem.h>
#include <spi_flash.h>
#include <vsprintf.h>
#include <asm/io.h>
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/iopoll.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <u-boot/crc.h>
#include <mach/zrt.h>

#define REG(addr)		((void __iomem *)(addr))

#define CPM_CLKGR0		REG(0xb0000020)
#define CLKGR0_I2C0		BIT(7)
#define CLKGR0_SADC		BIT(13)
#define CLKGR0_RISCV		BIT(26)
#define CPM_OPCR		REG(0xb0000024)
#define OPCR_IDLE		BIT(31)
#define CPM_CIMCDR		REG(0xb000007c)
#define CIMCDR_CE		BIT(29)
#define CIMCDR_BUSY		BIT(28)

/*
 * What differs between the two SoCs: the PLL behind the sensor clock, one
 * ADC register, where the shared state lives and how the tag splits the
 * space after its segment area between firmware and sensor settings.
 */
#define ZRT_T23			IS_ENABLED(CONFIG_SOC_T23)

#define CIMCDR_SRC_MPLL		0x40000000
#define CIMCDR_SRC_VPLL		0x80000000
#define CIMCDR_SRC		(ZRT_T23 ? CIMCDR_SRC_MPLL : CIMCDR_SRC_VPLL)
#define CPM_MCLK_PLL		REG(ZRT_T23 ? 0xb0000014 : 0xb00000e0)
#define SADC_CLK		REG(ZRT_T23 ? 0xb0070020 : 0xb0070028)
#define ZRT_STATE		(ZRT_T23 ? 0xa3f10000 : 0xa3700000)
#define ZRT_PARAM		(ZRT_T23 ? 0xa3f18000 : 0xa3704000)
#define ZRT_FW_MAX		(ZRT_T23 ? 0x1a000 : 0x20000)
#define ZRT_SETTING_MAX		(ZRT_T23 ? 0x2e000 : 0x28000)

#define GPIO_PORT(port)		(0xb0010000 + (port) * 0x1000)
#define GPIO_INTS		0x14
#define GPIO_INTC		0x18
#define GPIO_MSKS		0x24
#define GPIO_MSKC		0x28
#define GPIO_PAT1S		0x34
#define GPIO_PAT1C		0x38
#define GPIO_PAT0S		0x44
#define GPIO_PAT0C		0x48
#define GPIO_PUENC		0x118
#define GPIO_PDENC		0x128
#define GPIO_I2C0		(BIT(12) | BIT(13))	/* PA12/13, function 1 */
#define GPIO_I2C1		(BIT(16) | BIT(17))	/* PA16/17, function 2 */
#define GPIO_MCLK		BIT(15)		/* PA15, function 1 */

#define TCU_TESR		REG(0xb0002014)
#define TCU_TDFR(ch)		REG(0xb0002040 + (ch) * 0x10)
#define TCU_TDHR(ch)		REG(0xb0002044 + (ch) * 0x10)
#define TCU_TCSR(ch)		REG(0xb000204c + (ch) * 0x10)
#define TCSR_PWM_EXTAL		0x184
#define PWM_CLOCK_HZ		24000000

#define I2C_BASE(bus)		(0xb0050000 + (bus) * 0x1000)
#define I2C_CTRL		0x00
#define I2C_CTRL_FAST_MASTER	0x65
#define I2C_TAR			0x04
#define I2C_DC			0x10
#define I2C_DC_STOP		BIT(9)
#define I2C_FHCNT		0x1c
#define I2C_FLCNT		0x20
#define I2C_INTM		0x30
#define I2C_RINTST		0x34
#define I2C_RINTST_STOP		BIT(9)
#define I2C_TXTL		0x3c
#define I2C_CTXOF		0x4c
#define I2C_CTXABRT		0x54
#define I2C_CSTP		0x60
#define I2C_ENB			0x6c
#define I2C_STA			0x70
#define I2C_STA_TFNF		BIT(1)
#define I2C_STA_TFE		BIT(2)
#define I2C_SDAHD		0x7c
#define I2C_TXABRT		0x80
#define I2C_SDASU		0x94
#define I2C_ENSTA		0x9c

#define SADC_ENA		REG(0xb0070000)
#define SADC_ENA_POWER_DOWN	BIT(15)
#define SADC_ENA_AUX0		BIT(0)
#define SADC_CTRL		REG(0xb0070008)
#define SADC_STATE		REG(0xb007000c)
#define SADC_DATA0		REG(0xb0070010)
#define SADC_CLK_DIV		0x1f7
#define SADC_DEFAULT_VREF_MV	3300

/* T31 core */
#define RISCV_ENABLE		REG(0xb2221004)
#define RISCV_HOLD		REG(0xb2221008)
#define RISCV_RECORD_MAGIC	0x55aaaa55
/* T23 core */
#define RISCV_BOOT_ADDR		REG(0xb2220004)
#define RISCV_T23_HOLD		REG(0xb22200f0)
#define RISCV_T23_LOAD		0x03ece000
#define RISCV_T23_MAGIC		0x43534952	/* "RISC" */

/* Shared with the RISC-V firmware and with the kernel's ISP driver */
#define ZRT_STATE_SIZE		0xac
#define ZRT_STATE_EV		0x74
#define ZRT_STATE_NIGHT		0x9c
#define ZRT_PARAM_EV		0x00
#define ZRT_PARAM_NIGHT		0x10
#define ZRT_PARAM_SENSOR	0x1c
#define ZRT_PARAM_SETTING	0x20
#define ZRT_PARAM_SETTING_DATA	0x34

#define ZRT_NIGHT_WHITE_LIGHT	2

/* T23: the tag format's version string, in the head segment */
#define ZRT_TAG_VERSION		0x800

/**
 * struct zrt_layout - what moved between tag format versions
 * @sensor_regs: offset of the register list in the sensor segment
 * @ae_table: offset of the exposure tables in their segment
 * @power_seq: the sensor segment describes the power-up (T23 "V4"); without
 *	it the loader pulses a fixed reset pin
 * @both_i2c: set up I2C1 as well as I2C0
 */
struct zrt_layout {
	u16 sensor_regs;
	u16 ae_table;
	bool power_seq;
	bool both_i2c;
};

static const struct zrt_layout zrt_layout_t31 = { 0x20, 0x3c };
static const struct zrt_layout zrt_layout_t23_v1 = { 0x24, 0x160, false, true };
static const struct zrt_layout zrt_layout_t23_v4 = { 0x54, 0x164, true };

static const struct zrt_layout *zrt_layout;

/*
 * Sensor segment. What follows the I2C address depends on the SoC: the T31
 * has the register and value widths there, the T23 the bus number first.
 */
struct zrt_sensor {
	u32 head;
	s32 len;
	u32 crc;
	u32 mclk;
	u32 pin_mask;
	u32 i2c_addr;
	u32 tail[];
};

/* T23 "V4" power-up description, after the widths */
struct zrt_pin_pulse {
	u32 idle_ms;		/* at the inactive level first, if not 0 */
	s32 gpio;
	u32 active;
	u32 active_ms;
};

struct zrt_power_seq {
	u32 enable;
	u32 reset_first;
	u32 interval_ms;
	struct zrt_pin_pulse pwdn;
	struct zrt_pin_pulse reset;
	u32 end_ms;
};

/* (register, value) list after it: 0xfffe is a delay in ms, 0xffff the end */
struct zrt_regval {
	u16 reg;
	u16 val;
};

#define ZRT_REG_DELAY		0xfffe
#define ZRT_REG_END		0xffff

/* T23 PWM descriptions: TCU channel and the pin that carries it */
struct zrt_pwm {
	s8 enable;
	s8 channel;
	s8 gpio;
	s8 func;
};

/* GPIO numbers of 0 or less mean "not fitted" throughout the table */
struct zrt_ae_table {
	u32 head;
	s32 len_day;
	s32 len_night;
	u32 crc;
	s32 led_mode;		/* 0, 2: high is on; 1, 3: low; 2, 3: T31 PWM */
	s32 led_gpio;
	s32 ircut_mode;		/* 0, 1: two levels; 2, 3: one pulse at night */
	s32 ircut_p;
	s32 ircut_n;
	s32 ircut_edge;
	s32 adc_threshold;	/* mV; negative: always day */
	s32 adc_direction;	/* 0: night at or below the threshold */
	s32 adc_vref;		/* mV, -1 for the default */
	s32 wl_level;		/* T31: 1 is active low; T23: the on level */
	s32 wl_gpio;
};

/* What the T23 has after it */
struct zrt_ae_t23 {
	s32 recovery_gpio;
	s32 recovery_level;
	struct zrt_pwm pwm;
	struct zrt_pwm pwm_led;
	struct zrt_pwm pwm_wl;
};

/* Day entries, then night entries, at the layout's ae_table offset */
struct zrt_ev {
	u32 mv;
	u32 ev;
};

struct zrt_blob {
	u32 head;
	s32 len;
	u32 crc;
	u8 data[];
};

struct zrt_light {
	const struct zrt_ae_table *ae;
	bool pwm;		/* the env gives a duty cycle */
	u32 pwm_freq;
	u32 pwm_duty;
};

/* Select a pin function, pulls off; "set" registers first, as the vendor does */
static void zrt_gpio_function(int port, int func, u32 mask)
{
	static const u8 set[] = { GPIO_INTS, GPIO_MSKS, GPIO_PAT1S, GPIO_PAT0S };
	void __iomem *base = REG(GPIO_PORT(port));
	int i;

	for (i = 0; i < 4; i++) {
		if (func & (8 >> i))
			writel(mask, base + set[i]);
	}
	for (i = 0; i < 4; i++) {
		if (!(func & (8 >> i)))
			writel(mask, base + set[i] + 4);
	}
	writel(mask, base + GPIO_PUENC);
	writel(mask, base + GPIO_PDENC);
}

static void zrt_gpio_out(int gpio, bool high)
{
	void __iomem *base;
	u32 bit;

	if (gpio < 0)
		return;
	base = REG(GPIO_PORT(gpio / 32));
	bit = BIT(gpio % 32);

	writel(bit, base + GPIO_INTC);
	writel(bit, base + GPIO_MSKS);
	writel(bit, base + GPIO_PAT1C);
	writel(bit, base + (high ? GPIO_PAT0S : GPIO_PAT0C));
}

static void zrt_set_mclk(u32 hz)
{
	u32 pll = readl(CPM_MCLK_PLL);
	u32 m = (pll >> 20) & 0xfff;
	u32 n = (pll >> 14) & 0x3f ?: 1;
	u32 od1 = (pll >> 11) & 0x7 ?: 1;
	u32 od0 = (pll >> 8) & 0x7 ?: 1;
	u32 rate = 24000000 / n * m / od1 / od0;
	u32 val;

	if (!hz)
		return;

	writel(CIMCDR_SRC | CIMCDR_CE |
	       ((DIV_ROUND_CLOSEST(rate, hz) - 1) & 0xff), CPM_CIMCDR);
	readl_poll_timeout(CPM_CIMCDR, val, !(val & CIMCDR_BUSY), 10000);
}

/* The vendor's fixed 400 kHz timing, which assumes a 100 MHz bus clock */
static void zrt_i2c_init(int bus)
{
	void __iomem *base = REG(I2C_BASE(bus));
	u32 val;

	if (bus == 0)
		zrt_gpio_function(0, 1, GPIO_I2C0);
	else if (bus == 1)
		zrt_gpio_function(0, 2, GPIO_I2C1);
	clrbits_le32(CPM_CLKGR0, CLKGR0_I2C0 << bus);

	clrbits_le32(base + I2C_CTRL, 0x28);
	writel(I2C_CTRL_FAST_MASTER, base + I2C_CTRL);
	writel(117, base + I2C_FHCNT);
	writel(124, base + I2C_FLCNT);
	writel(61, base + I2C_SDASU);
	writel(62, base + I2C_SDAHD);
	writel(0, base + I2C_INTM);
	writel(1, base + I2C_ENB);
	readl_poll_timeout(base + I2C_ENSTA, val, val & 1, 1000);
}

static int zrt_i2c_write(int bus, u32 addr, const u8 *buf, int len)
{
	void __iomem *base = REG(I2C_BASE(bus));
	u32 val;

	clrsetbits_le32(base + I2C_TAR, 0x13ff, addr);
	writel(0x20, base + I2C_TXTL);
	readl(base + I2C_CSTP);
	readl(base + I2C_CTXOF);
	readl(base + I2C_CTXABRT);

	while (len) {
		if (readl_poll_timeout(base + I2C_STA, val,
				       val & I2C_STA_TFNF, 100000))
			return -ETIMEDOUT;
		writel(*buf++ | (len == 1 ? I2C_DC_STOP : 0), base + I2C_DC);
		len--;
	}
	writel(0, base + I2C_TXTL);

	if (readl_poll_timeout(base + I2C_STA, val, val & I2C_STA_TFE, 150000))
		return -ETIMEDOUT;
	writel(0x58, base + I2C_RINTST);
	if (readl_poll_timeout(base + I2C_RINTST, val,
			       val & I2C_RINTST_STOP, 100000))
		return -ETIMEDOUT;

	return readl(base + I2C_TXABRT) & 0xffff ? -EIO : 0;
}

static int zrt_sensor_bus(const struct zrt_sensor *sensor)
{
	return ZRT_T23 ? sensor->tail[0] : 0;
}

static u32 zrt_sensor_reg_width(const struct zrt_sensor *sensor)
{
	return sensor->tail[ZRT_T23];
}

static u32 zrt_sensor_val_width(const struct zrt_sensor *sensor)
{
	return sensor->tail[ZRT_T23 + 1];
}

static void zrt_pin_pulse(const struct zrt_pin_pulse *pulse)
{
	if (pulse->gpio == -1)
		return;

	if (pulse->idle_ms) {
		zrt_gpio_out(pulse->gpio, !pulse->active);
		mdelay(pulse->idle_ms);
	}
	zrt_gpio_out(pulse->gpio, pulse->active);
	mdelay(pulse->active_ms);
	zrt_gpio_out(pulse->gpio, !pulse->active);
}

static void zrt_power_seq(const struct zrt_sensor *sensor)
{
	const struct zrt_power_seq *seq = (const void *)&sensor->tail[3];

	if (!seq->enable)
		return;

	zrt_pin_pulse(seq->reset_first ? &seq->reset : &seq->pwdn);
	mdelay(seq->interval_ms);
	zrt_pin_pulse(seq->reset_first ? &seq->pwdn : &seq->reset);
	mdelay(seq->end_ms);
}

/* Program the sensor from the tag's register list, as the firmware would */
static int zrt_sensor_program(const struct zrt_sensor *sensor)
{
	const struct zrt_regval *rv = (const void *)sensor +
				      zrt_layout->sensor_regs;
	int bus = zrt_sensor_bus(sensor);
	u8 buf[4];
	int n, ret;

	if (zrt_layout->power_seq)
		zrt_power_seq(sensor);

	for (; rv->reg != ZRT_REG_END; rv++) {
		if (rv->reg == ZRT_REG_DELAY) {
			mdelay(rv->val);
			continue;
		}

		n = 0;
		if (zrt_sensor_reg_width(sensor) == 2)
			buf[n++] = rv->reg >> 8;
		buf[n++] = rv->reg;
		buf[n++] = rv->val;
		if (zrt_sensor_val_width(sensor) == 2)
			buf[n++] = rv->val >> 8;
		ret = zrt_i2c_write(bus, sensor->i2c_addr, buf, n);
		if (ret)
			return ret;
	}

	return 0;
}

static void zrt_sensor_power(const struct zrt_sensor *sensor)
{
	zrt_gpio_function(0, 1, sensor->pin_mask);
	zrt_gpio_function(0, 1, GPIO_MCLK);
	zrt_set_mclk(sensor->mclk);

	/* Where the tag does not describe the power-up, the pins are fixed */
	if (!zrt_layout->power_seq) {
		zrt_gpio_out(CONFIG_XBURST_ZRT_SENSOR_POWER_GPIO, true);
		if (CONFIG_XBURST_ZRT_SENSOR_POWER_GPIO >= 0)
			mdelay(1);
		zrt_gpio_out(CONFIG_XBURST_ZRT_SENSOR_RESET_GPIO, false);
		mdelay(2);
		zrt_gpio_out(CONFIG_XBURST_ZRT_SENSOR_RESET_GPIO, true);
		mdelay(1);
	}

	/* The firmware talks to the sensor over I2C but sets nothing up */
	if (zrt_layout->both_i2c) {
		zrt_i2c_init(0);
		zrt_i2c_init(1);
	} else {
		zrt_i2c_init(zrt_sensor_bus(sensor));
	}
}

/* One conversion of the light sensor on AUX0, in mV */
static u32 zrt_read_light(const struct zrt_ae_table *ae)
{
	u32 vref = ae->adc_vref == -1 ? SADC_DEFAULT_VREF_MV : ae->adc_vref;
	u32 val;

	clrbits_le32(CPM_CLKGR0, CLKGR0_SADC);

	writel(SADC_ENA_POWER_DOWN, SADC_ENA);
	writel(0xffff, SADC_CTRL);
	writel(SADC_CLK_DIV, SADC_CLK);
	clrbits_le32(SADC_ENA, SADC_ENA_POWER_DOWN);
	mdelay(2);
	setbits_le32(SADC_ENA, SADC_ENA_AUX0);
	clrbits_le32(SADC_CTRL, 0xff00);
	if (readl_poll_timeout(SADC_STATE, val, val & 1, 100000))
		val = 0;
	else
		val = readl(SADC_DATA0) & 0x3ff;
	clrbits_le32(SADC_CTRL, 1);
	clrbits_le32(SADC_ENA, SADC_ENA_AUX0);
	setbits_le32(SADC_ENA, SADC_ENA_POWER_DOWN);

	/* The vendor loader never passes 0 on */
	return val * vref >> 10 ?: 1;
}

static void zrt_pwm_start(int channel, int gpio, int func, u32 period, u32 high)
{
	zrt_gpio_function(gpio / 32, func, BIT(gpio % 32));
	writel(period, TCU_TDFR(channel));
	writel(high, TCU_TDHR(channel));
	writel(TCSR_PWM_EXTAL, TCU_TCSR(channel));
	writel(BIT(channel), TCU_TESR);
}

static const struct zrt_ae_t23 *zrt_ae_t23(const struct zrt_light *light)
{
	return (const void *)(light->ae + 1);
}

/* The T23 tag says which TCU channel and pin; the T31 has PWM0 on PB17 */
static void zrt_pwm_on(const struct zrt_light *light, const struct zrt_pwm *pwm)
{
	u32 period = PWM_CLOCK_HZ / light->pwm_freq;

	if (!ZRT_T23) {
		zrt_pwm_start(0, 32 + 17, 0, period,
			      period * light->pwm_duty / 100);
		return;
	}
	if (pwm->enable == -1)
		return;

	zrt_pwm_start(pwm->channel, pwm->gpio, pwm->func,
		      (light->pwm_freq * 240 + 5000) / 10000,
		      (light->pwm_duty * 240 + 5000) / 10000);
}

static bool zrt_led_pwm(const struct zrt_light *light)
{
	if (ZRT_T23)
		return zrt_ae_t23(light)->pwm_led.enable;

	return light->pwm && light->ae->led_mode >= 2;
}

/* The T31 has two more LED modes, the PWM-capable twins of 0 and 1 */
static bool zrt_led_mode_valid(const struct zrt_ae_table *ae)
{
	return ae->led_mode >= 0 && ae->led_mode <= (ZRT_T23 ? 1 : 3);
}

static bool zrt_led_on_high(const struct zrt_ae_table *ae)
{
	return ae->led_mode == 0 || ae->led_mode == 2;
}

static bool zrt_wl_on_level(const struct zrt_ae_table *ae)
{
	return ZRT_T23 ? ae->wl_level : !ae->wl_level;
}

/* Infrared LED and IR-cut filter for day or night */
static void zrt_set_infrared(const struct zrt_light *light, bool night)
{
	const struct zrt_ae_table *ae = light->ae;

	if (zrt_led_mode_valid(ae) && ae->led_gpio > 0) {
		if (night && zrt_led_pwm(light))
			zrt_pwm_on(light, &zrt_ae_t23(light)->pwm_led);
		else
			zrt_gpio_out(ae->led_gpio, night == zrt_led_on_high(ae));
	}

	switch (ae->ircut_mode) {
	case 0:
	case 1:
		if (ae->ircut_p > 0 && ae->ircut_n > 0) {
			bool p = night == (ae->ircut_mode == 0);

			zrt_gpio_out(ae->ircut_p, p);
			zrt_gpio_out(ae->ircut_n, !p);
		}
		break;
	case 2:
	case 3:
		if (ae->ircut_edge > 0 && night) {
			zrt_gpio_out(ae->ircut_edge, ae->ircut_mode == 3);
			mdelay(1);
			zrt_gpio_out(ae->ircut_edge, ae->ircut_mode == 2);
		}
		break;
	}
}

/* Light the scene with the white LED and stay in day mode */
static void zrt_set_white_light(const struct zrt_light *light, bool on)
{
	const struct zrt_ae_table *ae = light->ae;

	if (ae->wl_gpio == -1 || ae->wl_level == -1)
		return;

	zrt_set_infrared(light, false);
	if (on && light->pwm && ae->led_mode < 2)
		zrt_pwm_on(light, &zrt_ae_t23(light)->pwm_wl);
	else
		zrt_gpio_out(ae->wl_gpio, on == zrt_wl_on_level(ae));
}

/* The first exposure for a light level: tables of (below this mV, EV) */
static u32 zrt_start_ev(const struct zrt_ae_table *ae, u32 mv, bool night)
{
	const struct zrt_ev *table = (const void *)ae + zrt_layout->ae_table;
	int first = night ? ae->len_day : 0;
	int count = night ? ae->len_night : ae->len_day;
	int i;

	for (i = first; i < first + count; i++) {
		if (mv < table[i].mv)
			return table[i].ev;
	}

	return 0;
}

static bool zrt_env_is(const char *env, const char *key, const char *val)
{
	const char *p = strstr(env, key);

	return p && !strncmp(p + strlen(key), val, strlen(val));
}

static u32 zrt_env_uint(const char *env, const char *key, u32 def)
{
	const char *p = strstr(env, key);

	return p ? dectoul(p + strlen(key), NULL) : def;
}

static bool zrt_blob_ok(const struct zrt_blob *blob, u32 max)
{
	return blob->len > 0 && blob->len <= max - sizeof(*blob) &&
	       crc32(0, blob->data, blob->len) == blob->crc;
}

/* "on" and "off" in the env decide; anything else leaves it to the light */
static bool zrt_night_mode(const struct zrt_tag *tag,
			   const struct zrt_ae_table *ae, const char *key,
			   u32 mv)
{
	s32 threshold = zrt_env_uint(tag->env, "adc_value=", ae->adc_threshold);

	if (zrt_env_is(tag->env, key, "off"))
		return false;
	if (zrt_env_is(tag->env, key, "on"))
		return true;
	if (threshold < 0)
		return false;

	return ae->adc_direction ? mv > threshold : mv <= threshold;
}

static bool zrt_fw_present(const struct zrt_blob *fw)
{
	if (ZRT_T23)
		return fw->head == RISCV_T23_MAGIC;

	return *(u32 *)fw->data == RISCV_RECORD_MAGIC;
}

/* T23: the firmware is one image that runs from a fixed address in DDR */
static void zrt_start_core_t23(const struct zrt_blob *fw)
{
	setbits_le32(RISCV_T23_HOLD, BIT(31));
	writel(RISCV_T23_LOAD, RISCV_BOOT_ADDR);
	memcpy((void *)CKSEG1ADDR(RISCV_T23_LOAD), fw->data, fw->len);
	clrbits_le32(RISCV_T23_HOLD, BIT(31));
	mdelay(2);
}

/*
 * T31: the firmware is a list of load records, each a magic, a destination
 * and a length ahead of its data. Destinations are DDR or the core's own
 * SRAM.
 */
static void zrt_start_core_t31(const struct zrt_blob *fw)
{
	const u32 *rec = (const u32 *)fw->data;
	int left = fw->len;

	setbits_le32(CPM_OPCR, OPCR_IDLE);
	clrbits_le32(CPM_CLKGR0, CLKGR0_RISCV);
	writel(1, RISCV_HOLD);
	writel(1, RISCV_ENABLE);

	while (left > 12 && rec[0] == RISCV_RECORD_MAGIC) {
		u32 len = rec[2];

		if (len > left - 12)
			break;
		memcpy((void *)CKSEG1ADDR(rec[1]), &rec[3], len);
		rec = (const void *)rec + 12 + len;
		left -= 12 + len;
	}

	writel(0, RISCV_HOLD);
	mdelay(3);
}

int zrt_fast_start(struct udevice *flash, struct zrt_tag *tag)
{
	void *buf = map_sysmem(CONFIG_XBURST_ZRT_TAG_ADDR, 0);
	const struct zrt_sensor *sensor = tag->sensor;
	const struct zrt_blob *fw = buf + tag->area;
	const struct zrt_blob *setting = buf + tag->area + ZRT_FW_MAX;
	void *param = (void *)ZRT_PARAM;
	void *state = (void *)ZRT_STATE;
	struct zrt_light light;
	bool night, white;
	u32 mv, ev;
	int ret;

	if (!sensor || !tag->ae_table)
		return -ENOENT;

	/*
	 * T23 tags changed layout with every loader generation, and reading
	 * one wrongly means driving arbitrary pins. Only the SDK formats,
	 * which name themselves, are taken.
	 */
	if (!ZRT_T23)
		zrt_layout = &zrt_layout_t31;
	else if (!strncmp(buf + ZRT_TAG_VERSION, "V4.", 3))
		zrt_layout = &zrt_layout_t23_v4;
	else if (!strncmp(buf + ZRT_TAG_VERSION, "V1.", 3))
		zrt_layout = &zrt_layout_t23_v1;
	else
		return -EPROTONOSUPPORT;

	ret = spi_flash_read_dm(flash, CONFIG_XBURST_ZRT_TAG_OFFSET + tag->area,
				ZRT_FW_MAX + ZRT_SETTING_MAX, buf + tag->area);
	if (ret)
		return ret;

	memset(param, 0, ZRT_PARAM_SETTING_DATA);
	writel(0x400, param + 0x00);
	writel(0x400, param + 0x04);
	writel(0x400, param + 0x08);
	writel(0x400, param + 0x0c);
	writel(0x100, param + 0x14);
	writel(0x100, param + 0x18);
	writel(250, param + 0x24);
	writel(100, param + 0x28);
	writel(0x200, param + 0x2c);
	writel(0x200, param + 0x30);
	if (ZRT_T23)
		memset(state, 0, ZRT_STATE_SIZE);

	light.ae = tag->ae_table;
	light.pwm = strstr(tag->env, "pwm_duty=");
	light.pwm_duty = zrt_env_uint(tag->env, "pwm_duty=", 50);
	light.pwm_freq = zrt_env_uint(tag->env, "pwm_freq=", 80000) ?: 80000;
	if (ZRT_T23 && zrt_ae_t23(&light)->pwm.enable == 1)
		zrt_pwm_on(&light, &zrt_ae_t23(&light)->pwm);

	zrt_sensor_power(sensor);
	writel((ulong)sensor, param + ZRT_PARAM_SENSOR);

	mv = zrt_read_light(light.ae);
	night = zrt_night_mode(tag, light.ae, "ir_mode=", mv);
	if (ZRT_T23) {
		/* White light is its own env key, and only lit at night */
		white = strstr(tag->env, "wl_mode=") && night &&
			zrt_night_mode(tag, light.ae, "wl_mode=", mv);
		ev = zrt_start_ev(light.ae, mv, night);
	} else {
		white = zrt_env_is(tag->env, "ir_mode=", "led");
		ev = zrt_start_ev(light.ae, mv, night && !white);
	}
	if (white)
		zrt_set_white_light(&light, night);
	else
		zrt_set_infrared(&light, night);

	writel(white ? ZRT_NIGHT_WHITE_LIGHT : night, param + ZRT_PARAM_NIGHT);
	writel(white ? ZRT_NIGHT_WHITE_LIGHT : night, state + ZRT_STATE_NIGHT);
	writel(ev, param + ZRT_PARAM_EV);
	writel(ev, state + ZRT_STATE_EV);
	log_debug("zrt: light %u mV, night %d, ev %u\n", mv, night, ev);

	tag->sensor_setting_fw = zrt_blob_ok(setting, ZRT_SETTING_MAX) ? 0 : -1;

	/* No firmware is no error: the sensor is then programmed from here */
	if (!zrt_fw_present(fw)) {
		tag->riscv_fw = 0;
		tag->sensor_i2c_error = zrt_sensor_program(sensor) ? -1 : 0;
		return tag->sensor_i2c_error;
	}

	tag->riscv_fw = -1;
	if (!zrt_blob_ok(fw, ZRT_FW_MAX) || tag->sensor_setting_fw)
		return -EINVAL;

	memcpy(param + ZRT_PARAM_SETTING_DATA, setting, ZRT_SETTING_MAX);
	writel((ulong)param + ZRT_PARAM_SETTING_DATA, param + ZRT_PARAM_SETTING);
	if (ZRT_T23)
		zrt_start_core_t23(fw);
	else
		zrt_start_core_t31(fw);
	tag->riscv_fw = 0;

	return 0;
}

void zrt_fast_start_handover(void)
{
	/* The T23 loader takes the core's idle request away again */
	if (ZRT_T23)
		clrbits_le32(CPM_OPCR, OPCR_IDLE);
}
