#include <zephyr/kernel.h>
#include "led_fx/led_fx.h"
#include "chg_pins/chg_pins.h"

int main(void)
{
	if (chg_init()) {
		printk("charge pins not ready\n");
		return 0;
	}
	if (led_fx_init()) {
		printk("strip not ready\n");
		return 0;
	}

	/* LED test: their ground return shifts CHG_IMON by ~25 mV.
	 * Set v = flip ? 255 : 0 to toggle white/off on each read. */
	struct led_rgb leds[NUM_LEDS];
	bool flip = false;

	while (1) {

		/* turn on/off */
		chg_set(true);

		// uint8_t v = 0;
		uint8_t v = flip ? 0 : 0;
		for (int i = 0; i < NUM_LEDS; i++) {
			leds[i] = (struct led_rgb){ .r = v, .g = v, .b = v };
		}
		update_color(leds);
		flip = !flip;

		int32_t raw100 = chg_imon_raw100();   /* one (averaged) read, so raw, mV and mA match */
		if (raw100 < 0) {
			printk("adc read failed\n");
			continue;
		}
		int32_t ua = chg_imon_ua(raw100);
		printk("led %s  chg %s  imon raw=%d.%02d  %d mV  %d.%02d mA\n",
		       v ? "ON " : "OFF", chg_is_on() ? "ON " : "OFF",
		       raw100 / 100, raw100 % 100, chg_imon_mv(raw100), ua / 1000, (ua % 1000) / 10);
		// k_msleep(2000);                  /* pause to copy the line */
	}
}
