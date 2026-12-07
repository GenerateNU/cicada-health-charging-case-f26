#include <zephyr/kernel.h>
#include "led_fx/led_fx.h"
#include "chg_pins/chg_pins.h"
#include "lid_sense/lid_sense.h"
#include "usbc_sense/usbc_sense.h"
#include "uv_led/uv_led.h"

/* Bench test: toggle the charge output each second and print CHG_IMON in both states.
 * Expect raw ~1–2 / 0 mA while off, and the load current while on. LEDs stay off,
 * because their ground return shifts CHG_IMON by ~25 mV. Never returns. */
static __unused void test_charge(void)
{
	battery_show(0, LED_HEX(0));   /* LEDs off */

	for (bool on = true;; on = !on) {
		chg_set(on);
		k_msleep(100);             /* let the output ramp (dV/dt cap C17) */

		int32_t raw100 = chg_imon_raw100();
		if (raw100 < 0) {
			printk("adc read failed\n");
			continue;
		}
		int32_t ua = chg_imon_ua(raw100);
		printk("chg %s  imon raw=%d.%02d  %d mV  %d.%02d mA\n", chg_is_on() ? "ON " : "OFF",
		       raw100 / 100, raw100 % 100, chg_imon_mv(raw100), ua / 1000, (ua % 1000) / 10);
		k_msleep(1000);
	}
}

/* Bench test: run every led_fx effect in turn, forever. Charge output stays off. */
static __unused void test_leds(void)
{
	static const int levels[] = { 0, 10, 30, 60, 90, 100 };

	while (1) {
		printk("bounce: default, then spring\n");
	// bounce();
		// bounce(.ease = ease_spring, .color = LED_HEX(0x0040FF), .ms = 2000);

		// for (size_t i = 0; i < ARRAY_SIZE(levels); i++) {
			// printk("battery_show %d%%\n", levels[i]);
			// battery_show(levels[i], LED_HEX(0x00FF00));
			// k_msleep(1000);
		// }

		// for (size_t i = 1; i < ARRAY_SIZE(levels) - 1; i++) {
			// printk("battery_charging %d%%\n", levels[i]);
			// for (int n = 0; n < 100; n++) {
				battery_charging(levels[2], LED_HEX(0xFF7800));
			// }
		// }
	}
}


/*
 * Called automatically by lid_sense every time the lid opens or closes (we never call it).
 * It runs in the system workqueue a moment after the interrupt, so it's safe to call other
 * drivers here. Keep it short: no bounce()/battery_charging(), they block for seconds.
 */
static void on_lid(bool closed)
{
	printk("lid %s\n", closed ? "CLOSED" : "OPEN");
	if (closed) {
		battery_show(100, LED_HEX(0x00ff88)); //blue
	}
	else{
		battery_show(100, LED_HEX(0xff0000));
	}
	/* lid opened → this is where UV / charging would be stopped */
}

int main(void)
{
	if (chg_init()) {
		printk("charge pins not ready\n");
		return 0;
	}
	
	chg_set(false);

	if (led_fx_init()) {
		printk("strip not ready\n");
		return 0;
	}
	// battery_show(50, LED_HEX(0xAA4A44));
	/* Set up the lid sensor and hand it on_lid. From here on, every lid change calls on_lid
	 * by itself through the PA0 interrupt, even after main() returns. */
	if (lid_init(on_lid)) {
		printk("lid sense not ready\n");
		return 0;
	}
	
	if(lid_is_closed()) {
		battery_show(100, LED_HEX(0x00ff88));
	}else{
		battery_show(100, LED_HEX(0xff0000));

	}

	if (usbc_init()){
		printk("USB-C sense not ready\n");
		return 0;
	}
	printk("USB-C max current: %d mA\n", usbc_max_ma());

	if(uv_init()){
		printk("UV LED not ready\n");
		return 0;
	}
	printk("uv_set: %d\n", uv_set(true));   /* 0 = on, -13 = refused (lid open) */

	/* pick one */
	// test_charge();
	// test_leds();

	/* debug heartbeat: if t resets to 0 (and "uv_set" prints again), the MCU rebooted */
	while (1) {
		printk("alive t=%lld ms\n", k_uptime_get());
		k_msleep(250);
	}
	return 0;
}
