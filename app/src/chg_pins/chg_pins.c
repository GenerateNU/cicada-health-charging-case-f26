/*
 * chg_pins: charge output (J5) for the CHG_CASE board. API in chg_pins.h.
 * Pins come from devicetree `zephyr,user`: chg-en-gpios (PB0 EFUSE_CHG_EN) and the first
 * io-channels entry (ADC1 IN16 on PA12 = CHG_IMON, the U6 ILM pin across R18 3.83 kΩ).
 */
#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/adc.h>
#include "chg_pins.h"

#define CHG_IMON_SAMPLES 1000   /* ADC reads per chg_imon_raw100() */

/* Bench calibration (meter in series with a J5 load), CHG_CASE board 2026-11-30:
 *   5.00 mA → raw 11,   7.25–7.5 mA → raw 14–15,   96–100 mA → raw 291–302
 *   enabled, J5 floating → raw 9–10 (IMON offset); disabled → raw 1–2
 * Line through the widest span (5 mA and 98 mA), ≈0.33 mA/count.
 * ponytail: two-point line; reads ~1.2 mA low at 7.4 mA. Add a mid point (~30–50 mA) to check
 * linearity; TPS259631 IMON is only specified 0.125–2 A. */
#define IMON_ZERO_RAW 11     /* below this → 0 mA (offset/noise) */
#define CAL_RAW1      11
#define CAL_UA1       5000
#define CAL_RAW2      297    /* midpoint of 291–302 */
#define CAL_UA2       98000

static const struct adc_dt_spec imon = ADC_DT_SPEC_GET(DT_PATH(zephyr_user));
static const struct gpio_dt_spec chg_en = GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), chg_en_gpios);
static bool chg_on;

int chg_init(void)
{
	if (!gpio_is_ready_dt(&chg_en) || gpio_pin_configure_dt(&chg_en, GPIO_OUTPUT_INACTIVE)) {
		return -ENODEV;
	}
	if (!adc_is_ready_dt(&imon) || adc_channel_setup_dt(&imon)) {
		return -ENODEV;
	}
	return 0;
}

void chg_set(bool on)
{
	gpio_pin_set_dt(&chg_en, on);
	chg_on = on;
}

bool chg_is_on(void)
{
	return chg_on;
}

int32_t chg_imon_raw100(void)
{
	int16_t raw;
	struct adc_sequence seq = { .buffer = &raw, .buffer_size = sizeof(raw) };
	int32_t sum = 0;

	adc_sequence_init_dt(&imon, &seq);
	for (int i = 0; i < CHG_IMON_SAMPLES; i++) {
		if (adc_read_dt(&imon, &seq)) {
			return -EIO;
		}
		sum += raw;
	}
	return sum * 100 / CHG_IMON_SAMPLES;   /* max 4095 × 1000 fits in int32 */
}

int32_t chg_imon_mv(int32_t raw100)
{
	int32_t mv = (raw100 + 50) / 100;      /* rounded counts */

	adc_raw_to_millivolts_dt(&imon, &mv);
	return mv;
}

int32_t chg_imon_ua(int32_t raw100)
{
	if (!chg_on || raw100 < IMON_ZERO_RAW * 100) {   /* IMON is unpowered while off */
		return 0;
	}
	return CAL_UA1 + (int64_t)(raw100 - CAL_RAW1 * 100) * (CAL_UA2 - CAL_UA1) /
	       ((CAL_RAW2 - CAL_RAW1) * 100);
}
