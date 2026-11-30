// SPDX-License-Identifier: GPL-2.0+
/*
 * Ingenic Zeratul fast start (T31): get the image sensor and the SoC's
 * RISC-V core going before the kernel is loaded.
 *
 * The core runs a firmware from the tag that programs the sensor and lets
 * exposure and white balance settle while Linux boots. The loader powers the
 * sensor, reads the ambient light, picks day or night and a first exposure
 * from the tag's table, leaves all of it in a block of RAM that the firmware
 * and the kernel's ISP driver both read, and releases the core.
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
#define CIMCDR_SRC_VPLL		(2 << 30)
#define CIMCDR_CE		BIT(29)
#define CIMCDR_BUSY		BIT(28)
#define CPM_CPVPCR		REG(0xb00000e0)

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
#define GPIO_MCLK		BIT(15)		/* PA15, function 1 */
#define GPIO_PWM0		BIT(17)		/* PB17, function 0 */

#define TCU_TESR		REG(0xb0002014)
#define TCU_TDFR0		REG(0xb0002040)
#define TCU_TDHR0		REG(0xb0002044)
#define TCU_TCSR0		REG(0xb000204c)
#define TCSR0_PWM_EXTAL		0x184
#define PWM_CLOCK_HZ		24000000

#define SADC_ENA		REG(0xb0070000)
#define SADC_ENA_POWER_DOWN	BIT(15)
#define SADC_ENA_AUX0		BIT(0)
#define SADC_CTRL		REG(0xb0070008)
#define SADC_STATE		REG(0xb007000c)
#define SADC_DATA0		REG(0xb0070010)
#define SADC_CLK		REG(0xb0070028)
#define SADC_CLK_DIV		0x1f7
#define SADC_DEFAULT_VREF_MV	3300

#define RISCV_ENABLE		REG(0xb2221004)
#define RISCV_HOLD		REG(0xb2221008)
#define RISCV_RECORD_MAGIC	0x55aaaa55

/* Shared with the RISC-V firmware and with the kernel's ISP driver */
#define ZRT_STATE		0xa3700000
#define ZRT_STATE_EV		0x74
#define ZRT_STATE_NIGHT		0x9c
#define ZRT_PARAM		0xa3704000
#define ZRT_PARAM_EV		0x00
#define ZRT_PARAM_NIGHT		0x10
#define ZRT_PARAM_SENSOR	0x1c
#define ZRT_PARAM_SETTING	0x20
#define ZRT_PARAM_SETTING_DATA	0x34

/* After the segment area: the RISC-V firmware, then the sensor settings */
#define ZRT_FW_MAX		0x20000
#define ZRT_SETTING_MAX		0x28000

#define ZRT_NIGHT_WHITE_LIGHT	2

struct zrt_sensor {
	u32 head;
	s32 len;
	u32 crc;
	u32 mclk;
	u32 pin_mask;
	u32 i2c_addr;
	u32 reg_width;
	u32 val_width;
};

/* GPIO numbers of 0 or less mean "not fitted" throughout the table */
struct zrt_ae_table {
	u32 head;
	s32 len_day;
	s32 len_night;
	u32 crc;
	s32 led_mode;		/* 0, 2: high is on; 1, 3: low; 2, 3: may PWM */
	s32 led_gpio;
	s32 ircut_mode;		/* 0, 1: two levels; 2, 3: one pulse at night */
	s32 ircut_p;
	s32 ircut_n;
	s32 ircut_edge;
	s32 adc_threshold;	/* mV; negative: always day */
	s32 adc_direction;	/* 0: night at or below the threshold */
	s32 adc_vref;		/* mV, -1 for the default */
	s32 wl_active_low;
	s32 wl_gpio;
	struct {
		u32 mv;
		u32 ev;
	} table[];		/* day entries, then night entries */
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

static void zrt_gpio_function(int port, int func, u32 mask)
{
	void __iomem *base = REG(GPIO_PORT(port));

	writel(mask, base + (func & 8 ? GPIO_INTS : GPIO_INTC));
	writel(mask, base + (func & 4 ? GPIO_MSKS : GPIO_MSKC));
	writel(mask, base + (func & 2 ? GPIO_PAT1S : GPIO_PAT1C));
	writel(mask, base + (func & 1 ? GPIO_PAT0S : GPIO_PAT0C));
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
	u32 pll = readl(CPM_CPVPCR);
	u32 m = (pll >> 20) & 0xfff;
	u32 n = (pll >> 14) & 0x3f ?: 1;
	u32 od1 = (pll >> 11) & 0x7 ?: 1;
	u32 od0 = (pll >> 8) & 0x7 ?: 1;
	u32 rate = 24000000 / n * m / od1 / od0;
	u32 val;

	if (!hz)
		return;

	writel(CIMCDR_SRC_VPLL | CIMCDR_CE |
	       ((DIV_ROUND_CLOSEST(rate, hz) - 1) & 0xff), CPM_CIMCDR);
	readl_poll_timeout(CPM_CIMCDR, val, !(val & CIMCDR_BUSY), 10000);
}

static void zrt_sensor_power(const struct zrt_sensor *sensor)
{
	zrt_gpio_function(0, 1, sensor->pin_mask);
	zrt_gpio_function(0, 1, GPIO_MCLK);
	zrt_set_mclk(sensor->mclk);

	zrt_gpio_out(CONFIG_XBURST_ZRT_SENSOR_POWER_GPIO, true);
	mdelay(1);
	zrt_gpio_out(CONFIG_XBURST_ZRT_SENSOR_RESET_GPIO, false);
	mdelay(2);
	zrt_gpio_out(CONFIG_XBURST_ZRT_SENSOR_RESET_GPIO, true);
	mdelay(1);

	/* The firmware talks to the sensor on I2C0 but sets neither up */
	zrt_gpio_function(0, 1, GPIO_I2C0);
	clrbits_le32(CPM_CLKGR0, CLKGR0_I2C0);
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

static void zrt_pwm_on(const struct zrt_light *light)
{
	u32 period = PWM_CLOCK_HZ / light->pwm_freq;

	zrt_gpio_function(1, 0, GPIO_PWM0);
	writel(period, TCU_TDFR0);
	writel(period * light->pwm_duty / 100, TCU_TDHR0);
	writel(TCSR0_PWM_EXTAL, TCU_TCSR0);
	writel(1, TCU_TESR);
}

/* Infrared LED and IR-cut filter for day or night */
static void zrt_set_infrared(const struct zrt_light *light, bool night)
{
	const struct zrt_ae_table *ae = light->ae;
	bool on_high = ae->led_mode == 0 || ae->led_mode == 2;
	bool can_pwm = ae->led_mode == 2 || ae->led_mode == 3;

	if (ae->led_mode >= 0 && ae->led_mode <= 3 && ae->led_gpio > 0) {
		if (night && light->pwm && can_pwm)
			zrt_pwm_on(light);
		else
			zrt_gpio_out(ae->led_gpio, night == on_high);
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

/* "ir_mode=led": light the scene with the white LED and stay in day mode */
static void zrt_set_white_light(const struct zrt_light *light, bool on)
{
	const struct zrt_ae_table *ae = light->ae;

	if (ae->wl_gpio == -1 || ae->wl_active_low == -1)
		return;

	zrt_set_infrared(light, false);
	if (on && light->pwm && ae->led_mode < 2)
		zrt_pwm_on(light);
	else
		zrt_gpio_out(ae->wl_gpio, on != !!ae->wl_active_low);
}

/* The first exposure for a light level: tables of (below this mV, EV) */
static u32 zrt_start_ev(const struct zrt_ae_table *ae, u32 mv, bool night)
{
	int first = night ? ae->len_day : 0;
	int count = night ? ae->len_night : ae->len_day;
	int i;

	for (i = first; i < first + count; i++) {
		if (mv < ae->table[i].mv)
			return ae->table[i].ev;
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

/*
 * The firmware is a list of load records, each a magic, a destination and a
 * length ahead of its data. Destinations are DDR or the core's own SRAM.
 */
static void zrt_start_core(const struct zrt_blob *fw)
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

	tag->riscv_fw = -1;
	tag->sensor_setting_fw = -1;
	if (!sensor || !tag->ae_table)
		return -ENOENT;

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

	zrt_sensor_power(sensor);
	writel((ulong)sensor, param + ZRT_PARAM_SENSOR);

	light.ae = tag->ae_table;
	light.pwm = strstr(tag->env, "pwm_duty=");
	light.pwm_duty = zrt_env_uint(tag->env, "pwm_duty=", 50);
	light.pwm_freq = zrt_env_uint(tag->env, "pwm_freq=", 80000) ?: 80000;

	mv = zrt_read_light(light.ae);
	white = zrt_env_is(tag->env, "ir_mode=", "led");
	if (zrt_env_is(tag->env, "ir_mode=", "off")) {
		night = false;
	} else if (zrt_env_is(tag->env, "ir_mode=", "on")) {
		night = true;
	} else {
		s32 threshold = zrt_env_uint(tag->env, "adc_value=",
					     light.ae->adc_threshold);

		if (threshold < 0)
			night = false;
		else if (light.ae->adc_direction)
			night = mv > threshold;
		else
			night = mv <= threshold;
	}

	ev = zrt_start_ev(light.ae, mv, night && !white);
	if (white)
		zrt_set_white_light(&light, night);
	else
		zrt_set_infrared(&light, night);

	writel(white ? ZRT_NIGHT_WHITE_LIGHT : night, param + ZRT_PARAM_NIGHT);
	writel(white ? ZRT_NIGHT_WHITE_LIGHT : night, state + ZRT_STATE_NIGHT);
	writel(ev, param + ZRT_PARAM_EV);
	writel(ev, state + ZRT_STATE_EV);
	log_debug("zrt: light %u mV, night %d, ev %u\n", mv, night, ev);

	if (zrt_blob_ok(setting, ZRT_SETTING_MAX))
		tag->sensor_setting_fw = 0;
	if (!zrt_blob_ok(fw, ZRT_FW_MAX) ||
	    *(u32 *)fw->data != RISCV_RECORD_MAGIC || tag->sensor_setting_fw)
		return -EINVAL;

	memcpy(param + ZRT_PARAM_SETTING_DATA, setting, ZRT_SETTING_MAX);
	writel((ulong)param + ZRT_PARAM_SETTING_DATA, param + ZRT_PARAM_SETTING);
	zrt_start_core(fw);
	tag->riscv_fw = 0;

	return 0;
}
