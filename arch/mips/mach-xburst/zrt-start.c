// SPDX-License-Identifier: GPL-2.0+
/*
 * Ingenic Zeratul fast start (T31, T23, T30): get the image sensor and the
 * SoC's RISC-V core going before the kernel is loaded.
 *
 * The core runs a firmware from the tag that programs the sensor and lets
 * exposure and white balance settle while Linux boots. The loader powers the
 * sensor, reads the ambient light, picks day or night and a first exposure
 * from the tag's table, leaves all of it in a block of RAM that the firmware
 * and the kernel's ISP driver both read, and releases the core. A tag without
 * firmware has the loader program the sensor itself.
 *
 * The board's side of it, which pins and clocks the sensor has and where the
 * light sensor and the LED's PWM are, comes from the device tree. The tag
 * names GPIOs, the I2C bus and PWM channels by number.
 *
 * The T30 has no core and its tags no exposure table. Its loader only powers
 * and programs the sensor and leaves the light level where the kernel's ISP
 * driver picks it up.
 */

#include <adc.h>
#include <clk.h>
#include <dm.h>
#include <i2c.h>
#include <log.h>
#include <mapmem.h>
#include <pwm.h>
#include <regmap.h>
#include <vsprintf.h>
#include <asm/gpio.h>
#include <asm/io.h>
#include <dm/device_compat.h>
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/kernel.h>
#include <linux/sizes.h>
#include <linux/string.h>
#include <linux/time.h>
#include <u-boot/crc.h>
#include <mach/lzma.h>
#include <mach/zrt.h>

#define CPM_OPCR		0x24
#define OPCR_IDLE		BIT(31)

#define SADC_DEFAULT_VREF_MV	3300
#define SADC_LIGHT_CHANNEL	0
/* The T30's light level is the mean of this many conversions */
#define ZRT_LIGHT_SAMPLES	5

/* T31 core */
#define RISCV_ENABLE		0x04
#define RISCV_HOLD		0x08
#define RISCV_RECORD_MAGIC	0x55aaaa55
/* T23 core */
#define RISCV_T23_BOOT_ADDR	0x04
#define RISCV_T23_HOLD		0xf0
#define RISCV_T23_LOAD		0x03ece000
#define RISCV_T23_MAGIC		0x43534952	/* "RISC" */

/* Shared with the RISC-V firmware and with the kernel's ISP driver */
#define ZRT_STATE_SIZE		0xac
/* One block per sensor */
#define ZRT_STATE_STEP		0x1000
#define ZRT_STATE_EV		0x74
#define ZRT_STATE_NIGHT		0x9c
#define ZRT_PARAM_EV		0x00
#define ZRT_PARAM_NIGHT		0x10
#define ZRT_PARAM_SENSOR	0x1c
/* With two or three sensors: the second one's segment, and what follows moves */
#define ZRT_PARAM_SENSOR1	0x20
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

/**
 * struct zrt_soc - what differs between the two SoCs
 * @state: block of RAM shared with the firmware and the kernel
 * @param: the firmware's parameters, in the same block
 * @fw_max: space the tag has for the firmware, after its segment area
 * @setting_max: space it has for the sensor settings, after that
 * @setting_max_multi: the same per sensor, in a tag for two or three
 * @packed_tail: flash size of that space where a three-sensor tag packs it
 * @light: word the kernel's ISP driver reads the light level from, on a SoC
 *	without the core; 0 where the core and the tag's exposure table take
 *	it instead
 * @t23: T23 tag layouts and core
 */
struct zrt_soc {
	ulong state;
	ulong param;
	u32 fw_max;
	u32 setting_max;
	u32 setting_max_multi;
	u32 packed_tail;
	ulong light;
	bool t23;
};

/**
 * struct zrt_priv - the fast-start device
 * @soc: SoC description
 * @layout: layout of the tag being started
 * @core: RISC-V core control registers
 * @cpm: clock and power management registers
 * @mclk: sensor master clock
 * @core_clk: the core's clock, where it has a gate
 * @dev: the device
 * @adc: light sensor's ADC, NULL without one
 * @power: sensor supply enable, for tags that do not describe the power-up
 * @reset: sensor reset, for the same
 */
struct zrt_priv {
	const struct zrt_soc *soc;
	const struct zrt_layout *layout;
	void __iomem *core;
	struct regmap *cpm;
	struct clk mclk;
	struct clk core_clk;
	struct udevice *dev;
	struct udevice *adc;
	struct gpio_desc power;
	struct gpio_desc reset;
};

/* The tag numbers GPIOs 32 * port + pin */
static void zrt_gpio_out(int gpio, bool high)
{
	struct gpio_desc desc;
	char name[8];
	int ret;

	if (gpio < 0)
		return;

	snprintf(name, sizeof(name), "P%c%d", 'A' + gpio / 32, gpio % 32);
	ret = dm_gpio_lookup_name(name, &desc);
	if (ret) {
		log_debug("zrt: no GPIO %s\n", name);
		return;
	}

	/* -EBUSY: ours already, from an earlier level */
	dm_gpio_request(&desc, "zrt");
	dm_gpio_set_dir_flags(&desc, GPIOD_IS_OUT |
			      (high ? GPIOD_IS_OUT_ACTIVE : 0));
}

static int zrt_sensor_bus(struct zrt_priv *zrt, const struct zrt_sensor *sensor)
{
	return zrt->soc->t23 ? sensor->tail[0] : 0;
}

static u32 zrt_sensor_reg_width(struct zrt_priv *zrt,
				const struct zrt_sensor *sensor)
{
	return sensor->tail[zrt->soc->t23];
}

static u32 zrt_sensor_val_width(struct zrt_priv *zrt,
				const struct zrt_sensor *sensor)
{
	return sensor->tail[zrt->soc->t23 + 1];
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
static int zrt_sensor_program(struct zrt_priv *zrt,
			      const struct zrt_sensor *sensor)
{
	const struct zrt_regval *rv = (const void *)sensor +
				      zrt->layout->sensor_regs;
	struct udevice *bus, *chip;
	struct i2c_msg msg;
	u8 buf[4];
	int ret;

	if (zrt->layout->power_seq)
		zrt_power_seq(sensor);

	ret = uclass_get_device_by_seq(UCLASS_I2C, zrt_sensor_bus(zrt, sensor),
				       &bus);
	if (ret)
		return ret;
	ret = i2c_get_chip(bus, sensor->i2c_addr, 0, &chip);
	if (ret)
		return ret;

	msg.addr = sensor->i2c_addr;
	msg.flags = 0;
	msg.buf = buf;

	for (; rv->reg != ZRT_REG_END; rv++) {
		if (rv->reg == ZRT_REG_DELAY) {
			mdelay(rv->val);
			continue;
		}

		msg.len = 0;
		if (zrt_sensor_reg_width(zrt, sensor) == 2)
			buf[msg.len++] = rv->reg >> 8;
		buf[msg.len++] = rv->reg;
		buf[msg.len++] = rv->val;
		if (zrt_sensor_val_width(zrt, sensor) == 2)
			buf[msg.len++] = rv->val >> 8;
		ret = dm_i2c_xfer(chip, &msg, 1);
		if (ret)
			return ret;
	}

	return 0;
}

/* One clock, taken from the first sensor's segment, feeds every sensor */
static void zrt_sensor_power(struct zrt_priv *zrt, const struct zrt_tag *tag)
{
	const struct zrt_sensor *sensor = tag->sensor[0];
	struct udevice *bus;

	if (sensor->mclk)
		clk_set_rate(&zrt->mclk, sensor->mclk);

	/* Where the tag does not describe the power-up, the board does */
	if (!zrt->layout->power_seq) {
		if (dm_gpio_is_valid(&zrt->power)) {
			dm_gpio_set_dir_flags(&zrt->power, GPIOD_IS_OUT |
					      GPIOD_IS_OUT_ACTIVE);
			mdelay(1);
		}
		if (dm_gpio_is_valid(&zrt->reset)) {
			dm_gpio_set_dir_flags(&zrt->reset, GPIOD_IS_OUT |
					      GPIOD_IS_OUT_ACTIVE);
			mdelay(2);
			dm_gpio_set_value(&zrt->reset, 0);
			mdelay(1);
		}
	}

	/* The firmware talks to the sensor over I2C but sets nothing up */
	if (zrt->layout->both_i2c || tag->sensors > 1) {
		uclass_get_device_by_seq(UCLASS_I2C, 0, &bus);
		uclass_get_device_by_seq(UCLASS_I2C, 1, &bus);
	} else {
		uclass_get_device_by_seq(UCLASS_I2C,
					 zrt_sensor_bus(zrt, sensor), &bus);
	}
}

/* One conversion of the light sensor, in mV */
static u32 zrt_adc_mv(struct zrt_priv *zrt, u32 vref)
{
	unsigned int val = 0, mask = 0x3ff;

	if (CONFIG_IS_ENABLED(ADC) && zrt->adc) {
		adc_data_mask(zrt->adc, &mask);
		if (adc_start_channel(zrt->adc, SADC_LIGHT_CHANNEL) ||
		    adc_channel_data(zrt->adc, SADC_LIGHT_CHANNEL, &val))
			val = 0;
		adc_stop(zrt->adc);
	}

	return val * vref / (mask + 1);
}

static u32 zrt_read_light(struct zrt_priv *zrt, const struct zrt_ae_table *ae)
{
	u32 vref = ae->adc_vref == -1 ? SADC_DEFAULT_VREF_MV : ae->adc_vref;

	/* The vendor loader never passes 0 on */
	return zrt_adc_mv(zrt, vref) ?: 1;
}

static const struct zrt_ae_t23 *zrt_ae_t23(const struct zrt_light *light)
{
	return (const void *)(light->ae + 1);
}

/* The T23 tag says which channel; the T31 has the LED on PWM0 */
static void zrt_pwm_on(struct zrt_priv *zrt, const struct zrt_light *light,
		       const struct zrt_pwm *pwm)
{
	u32 period = NSEC_PER_SEC / light->pwm_freq;
	struct udevice *dev;
	int channel = 0;

	/* Probed here, so that the pin is the LED's own until it is used */
	if (!CONFIG_IS_ENABLED(DM_PWM) ||
	    uclass_get_device_by_phandle(UCLASS_PWM, zrt->dev, "pwms", &dev))
		return;

	if (zrt->soc->t23) {
		if (pwm->enable == -1)
			return;
		channel = pwm->channel;
	}

	if (!pwm_set_config(dev, channel, period,
			    (u64)period * light->pwm_duty / 100))
		pwm_set_enable(dev, channel, true);
}

static bool zrt_led_pwm(struct zrt_priv *zrt, const struct zrt_light *light)
{
	if (zrt->soc->t23)
		return zrt_ae_t23(light)->pwm_led.enable;

	return light->pwm && light->ae->led_mode >= 2;
}

/* The T31 has two more LED modes, the PWM-capable twins of 0 and 1 */
static bool zrt_led_mode_valid(struct zrt_priv *zrt,
			       const struct zrt_ae_table *ae)
{
	return ae->led_mode >= 0 && ae->led_mode <= (zrt->soc->t23 ? 1 : 3);
}

static bool zrt_led_on_high(const struct zrt_ae_table *ae)
{
	return ae->led_mode == 0 || ae->led_mode == 2;
}

static bool zrt_wl_on_level(struct zrt_priv *zrt, const struct zrt_ae_table *ae)
{
	return zrt->soc->t23 ? ae->wl_level : !ae->wl_level;
}

/*
 * Infrared LED and IR-cut filter of one sensor, from its own table, for day
 * or night. What the tag says about PWM is in the first sensor's table only.
 */
static void zrt_set_infrared(struct zrt_priv *zrt,
			     const struct zrt_light *light,
			     const struct zrt_ae_table *ae, bool night)
{
	if (zrt_led_mode_valid(zrt, ae) && ae->led_gpio > 0) {
		if (night && zrt_led_pwm(zrt, light))
			zrt_pwm_on(zrt, light, &zrt_ae_t23(light)->pwm_led);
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
static void zrt_set_white_light(struct zrt_priv *zrt,
				const struct zrt_light *light,
				const struct zrt_ae_table *ae, bool on)
{
	if (ae->wl_gpio == -1 || ae->wl_level == -1)
		return;

	zrt_set_infrared(zrt, light, ae, false);
	if (on && light->pwm && ae->led_mode < 2)
		zrt_pwm_on(zrt, light, &zrt_ae_t23(light)->pwm_wl);
	else
		zrt_gpio_out(ae->wl_gpio, on == zrt_wl_on_level(zrt, ae));
}

/* The first exposure for a light level: tables of (below this mV, EV) */
static u32 zrt_start_ev(struct zrt_priv *zrt, const struct zrt_ae_table *ae,
			u32 mv, bool night)
{
	const struct zrt_ev *table = (const void *)ae + zrt->layout->ae_table;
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

static bool zrt_fw_present(struct zrt_priv *zrt, const struct zrt_blob *fw)
{
	if (zrt->soc->t23)
		return fw->head == RISCV_T23_MAGIC;

	return *(u32 *)fw->data == RISCV_RECORD_MAGIC;
}

/* T23: the firmware is one image that runs from a fixed address in DDR */
static void zrt_start_core_t23(struct zrt_priv *zrt, const struct zrt_blob *fw)
{
	/*
	 * The firmware starts the ISP, which stalls the whole SoC unless the
	 * VPU and IVDC clocks are open and the VPU clock has its rate: what
	 * the decompressor sets up for itself.
	 */
	if (xburst_lzma_setup()) {
		dev_err(zrt->dev, "no VPU clock setup, core not started\n");
		return;
	}
	clk_enable(&zrt->core_clk);
	setbits_le32(zrt->core + RISCV_T23_HOLD, BIT(31));
	writel(RISCV_T23_LOAD, zrt->core + RISCV_T23_BOOT_ADDR);
	memcpy((void *)CKSEG1ADDR(RISCV_T23_LOAD), fw->data, fw->len);
	clrbits_le32(zrt->core + RISCV_T23_HOLD, BIT(31));
	mdelay(2);
}

/*
 * T31: the firmware is a list of load records, each a magic, a destination
 * and a length ahead of its data. Destinations are DDR or the core's own
 * SRAM.
 */
static void zrt_start_core_t31(struct zrt_priv *zrt, const struct zrt_blob *fw)
{
	const u32 *rec = (const u32 *)fw->data;
	int left = fw->len;

	/* The core's clocks have to survive the CPU going idle */
	regmap_update_bits(zrt->cpm, CPM_OPCR, OPCR_IDLE, OPCR_IDLE);
	clk_enable(&zrt->core_clk);
	writel(1, zrt->core + RISCV_HOLD);
	writel(1, zrt->core + RISCV_ENABLE);

	while (left > 12 && rec[0] == RISCV_RECORD_MAGIC) {
		u32 len = rec[2];

		if (len > left - 12)
			break;
		memcpy((void *)CKSEG1ADDR(rec[1]), &rec[3], len);
		rec = (const void *)rec + 12 + len;
		left -= 12 + len;
	}

	writel(0, zrt->core + RISCV_HOLD);
	mdelay(3);
}

static struct zrt_priv *zrt_get(void)
{
	struct udevice *dev;

	if (uclass_get_device_by_driver(UCLASS_MISC,
					DM_DRIVER_GET(zrt_fast_start), &dev))
		return NULL;

	return dev_get_priv(dev);
}

/*
 * Read what follows the segment area: the firmware, then the settings of each
 * sensor. A tag for three sensors has all of it packed, which nothing but
 * the stream's own header tells.
 */
static int zrt_read_tail(struct zrt_priv *zrt, const struct zrt_tag *tag,
			 void *buf, size_t len)
{
	u32 offs = CONFIG_XBURST_ZRT_TAG_OFFSET + tag->area;
	void *packed = buf + tag->area + ALIGN(len, SZ_4K);
	size_t unpacked;
	u32 head[2];
	int ret;

	ret = zrt_flash_read(offs, sizeof(head), head);
	if (ret)
		return ret;
	if (!zrt->soc->packed_tail || tag->sensors < ZRT_SEG_MAX_SENSORS ||
	    head[1] != len)
		return zrt_flash_read(offs, len, buf + tag->area);

	ret = zrt_flash_read(offs, zrt->soc->packed_tail, packed);
	if (ret)
		return ret;

	return xburst_lzma_decompress(packed, zrt->soc->packed_tail,
				      buf + tag->area, &unpacked);
}

/*
 * The T30's fast start: no core to start and no exposure table to choose
 * from. The kernel's ISP driver takes the light level from a fixed word and
 * finds the sensor programmed.
 */
static int zrt_fast_start_light(struct zrt_priv *zrt, struct zrt_tag *tag)
{
	u32 mv = 0;
	int i;

	for (i = 0; i < ZRT_LIGHT_SAMPLES; i++)
		mv += zrt_adc_mv(zrt, SADC_DEFAULT_VREF_MV);
	writel(mv / ZRT_LIGHT_SAMPLES, (void *)zrt->soc->light);

	zrt->layout = &zrt_layout_t31;
	zrt_sensor_power(zrt, tag);
	tag->sensor_i2c_error = zrt_sensor_program(zrt, tag->sensor[0]) ? -1 : 0;

	return tag->sensor_i2c_error;
}

int zrt_fast_start(struct zrt_tag *tag)
{
	void *buf = map_sysmem(CONFIG_XBURST_ZRT_TAG_ADDR, 0);
	const struct zrt_ae_table *ae = tag->ae_table[0];
	struct zrt_priv *zrt = zrt_get();
	/* With a second sensor its segment gets a word, and the rest moves */
	u32 shift = tag->sensors > 1 ? 4 : 0;
	const struct zrt_blob *fw, *setting;
	struct zrt_light light;
	void *param, *state;
	bool night, white;
	u32 setting_max;
	u32 mv, ev;
	int i, ret;

	if (!zrt)
		return -ENODEV;
	if (!tag->sensor[0])
		return -ENOENT;
	if (zrt->soc->light)
		return zrt_fast_start_light(zrt, tag);
	if (!ae)
		return -ENOENT;

	/*
	 * T23 tags changed layout with every loader generation, and reading
	 * one wrongly means driving arbitrary pins. Only the SDK formats,
	 * which name themselves, are taken.
	 */
	if (!zrt->soc->t23)
		zrt->layout = &zrt_layout_t31;
	else if (!strncmp(buf + ZRT_TAG_VERSION, "V4.", 3))
		zrt->layout = &zrt_layout_t23_v4;
	else if (!strncmp(buf + ZRT_TAG_VERSION, "V1.", 3))
		zrt->layout = &zrt_layout_t23_v1;
	else
		return -EPROTONOSUPPORT;

	setting_max = zrt->soc->setting_max;
	if (tag->sensors > 1) {
		if (!zrt->soc->setting_max_multi)
			return -EPROTONOSUPPORT;
		setting_max = zrt->soc->setting_max_multi;
	}

	fw = buf + tag->area;
	setting = buf + tag->area + zrt->soc->fw_max;
	param = (void *)zrt->soc->param;
	state = (void *)zrt->soc->state;

	ret = zrt_read_tail(zrt, tag, buf,
			    zrt->soc->fw_max + tag->sensors * setting_max);
	if (ret)
		return ret;

	memset(param, 0, ZRT_PARAM_SETTING_DATA + shift);
	writel(0x400, param + 0x00);
	writel(0x400, param + 0x04);
	writel(0x400, param + 0x08);
	writel(0x400, param + 0x0c);
	writel(0x100, param + 0x14);
	writel(0x100, param + 0x18);
	writel(250, param + 0x24 + shift);
	writel(100, param + 0x28 + shift);
	writel(0x200, param + 0x2c + shift);
	writel(0x200, param + 0x30 + shift);
	if (zrt->soc->t23)
		memset(state, 0, ZRT_STATE_SIZE);

	light.ae = ae;
	light.pwm = strstr(tag->env, "pwm_duty=");
	light.pwm_duty = zrt_env_uint(tag->env, "pwm_duty=", 50);
	light.pwm_freq = zrt_env_uint(tag->env, "pwm_freq=", 80000) ?: 80000;
	if (zrt->soc->t23 && zrt_ae_t23(&light)->pwm.enable == 1)
		zrt_pwm_on(zrt, &light, &zrt_ae_t23(&light)->pwm);

	zrt_sensor_power(zrt, tag);
	writel((ulong)tag->sensor[0], param + ZRT_PARAM_SENSOR);
	if (tag->sensors > 1)
		writel((ulong)tag->sensor[1], param + ZRT_PARAM_SENSOR1);

	/* One light reading and one decision for all sensors */
	mv = zrt_read_light(zrt, ae);
	night = zrt_night_mode(tag, ae, "ir_mode=", mv);
	if (zrt->soc->t23)
		/* White light is its own env key, and only lit at night */
		white = strstr(tag->env, "wl_mode=") && night &&
			zrt_night_mode(tag, ae, "wl_mode=", mv);
	else
		white = zrt_env_is(tag->env, "ir_mode=", "led");

	writel(white ? ZRT_NIGHT_WHITE_LIGHT : night, param + ZRT_PARAM_NIGHT);
	writel(white ? ZRT_NIGHT_WHITE_LIGHT : night, state + ZRT_STATE_NIGHT);

	/*
	 * Each sensor has its own LEDs, IR-cut filter and exposure table, and
	 * a state block of its own for the exposure. (The vendor's loader
	 * puts the third sensor's into the second one's block, where the
	 * kernel does not look for it.)
	 */
	for (i = 0; i < tag->sensors; i++) {
		ae = tag->ae_table[i];

		ev = zrt_start_ev(zrt, ae, mv,
				  night && (zrt->soc->t23 || !white));
		if (white)
			zrt_set_white_light(zrt, &light, ae, night);
		else
			zrt_set_infrared(zrt, &light, ae, night);

		if (!i)
			writel(ev, param + ZRT_PARAM_EV);
		writel(ev, state + i * ZRT_STATE_STEP + ZRT_STATE_EV);
		log_debug("zrt: sensor %d: light %u mV, night %d, ev %u\n",
			  i, mv, night, ev);
	}

	tag->sensor_setting_fw = 0;
	for (i = 0; i < tag->sensors; i++) {
		if (!zrt_blob_ok((void *)setting + i * setting_max,
				 setting_max))
			tag->sensor_setting_fw = -1;
	}

	/*
	 * No firmware is no error: the sensors are then programmed from
	 * here. One that does not answer does not keep the others off.
	 */
	if (!zrt_fw_present(zrt, fw)) {
		tag->riscv_fw = 0;
		tag->sensor_i2c_error = 0;
		for (i = 0; i < tag->sensors; i++) {
			if (zrt_sensor_program(zrt, tag->sensor[i]))
				tag->sensor_i2c_error = -1;
		}

		return tag->sensor_i2c_error;
	}

	/* The firmware gets the first sensor's settings and finds the rest */
	tag->riscv_fw = -1;
	if (!zrt_blob_ok(fw, zrt->soc->fw_max) ||
	    !zrt_blob_ok(setting, setting_max))
		return -EINVAL;

	memcpy(param + ZRT_PARAM_SETTING_DATA + shift, setting, setting_max);
	writel((ulong)param + ZRT_PARAM_SETTING_DATA + shift,
	       param + ZRT_PARAM_SETTING + shift);
	if (zrt->soc->t23)
		zrt_start_core_t23(zrt, fw);
	else
		zrt_start_core_t31(zrt, fw);
	tag->riscv_fw = 0;

	return 0;
}

void zrt_fast_start_handover(void)
{
	struct zrt_priv *zrt = zrt_get();

	/* The T23 loader takes the core's idle request away again */
	if (zrt && zrt->soc->t23)
		regmap_update_bits(zrt->cpm, CPM_OPCR, OPCR_IDLE, 0);
}

static int zrt_probe(struct udevice *dev)
{
	struct zrt_priv *zrt = dev_get_priv(dev);
	int ret;

	zrt->dev = dev;
	zrt->soc = (const struct zrt_soc *)dev_get_driver_data(dev);
	/* The core's registers, where there is a core */
	zrt->core = dev_remap_addr(dev);
	if (!zrt->core && !zrt->soc->light)
		return -EINVAL;

	ret = regmap_init_mem(ofnode_parse_phandle(dev_ofnode(dev),
						   "ingenic,cpm", 0),
			      &zrt->cpm);
	if (ret)
		return ret;

	ret = clk_get_by_name(dev, "mclk", &zrt->mclk);
	if (ret)
		return ret;
	ret = clk_get_by_name_optional(dev, "core", &zrt->core_clk);
	if (ret)
		return ret;

	/* These are optional, and left alone until the sensor starts */
	if (CONFIG_IS_ENABLED(ADC))
		uclass_get_device_by_phandle(UCLASS_ADC, dev, "io-channels",
					     &zrt->adc);
	gpio_request_by_name(dev, "power-gpios", 0, &zrt->power, 0);
	gpio_request_by_name(dev, "reset-gpios", 0, &zrt->reset, 0);

	return 0;
}

static const struct zrt_soc zrt_soc_t31 = {
	.state = 0xa3700000,
	.param = 0xa3704000,
	.fw_max = 0x20000,
	.setting_max = 0x28000,
};

static const struct zrt_soc zrt_soc_t23 = {
	.state = 0xa3f10000,
	.param = 0xa3f18000,
	.fw_max = 0x1a000,
	.setting_max = 0x2e000,
	.setting_max_multi = 0x2d000,
	.packed_tail = 0x40000,
	.t23 = true,
};

/* Where the vendor loader leaves the light level and the kernel reads it */
static const struct zrt_soc zrt_soc_t30 = {
	.light = 0xa3fffffc,
};

static const struct udevice_id zrt_ids[] = {
	{ .compatible = "ingenic,t31-zeratul", .data = (ulong)&zrt_soc_t31 },
	{ .compatible = "ingenic,t23-zeratul", .data = (ulong)&zrt_soc_t23 },
	{ .compatible = "ingenic,t30-zeratul", .data = (ulong)&zrt_soc_t30 },
	{ }
};

U_BOOT_DRIVER(zrt_fast_start) = {
	.name = "zrt_fast_start",
	.id = UCLASS_MISC,
	.of_match = zrt_ids,
	.probe = zrt_probe,
	.priv_auto = sizeof(struct zrt_priv),
};
