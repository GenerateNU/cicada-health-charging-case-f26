#pragma once

#include <zephyr/drivers/led_strip.h>

#define STRIP_NODE DT_NODELABEL(led_strip)
#define NUM_LEDS   DT_PROP(STRIP_NODE, chain_length)

/* ---- 1. Setup ------------------------------------------------------------------------ */

int led_fx_init(void); // called once, 0 -> ok

/* ---- 2. Colors ----------------------------------------------------------------------- */

/* 0xRRGGBB → struct led_rgb, e.g. LED_HEX(0xFF7800). LED_HEX(0) = off. */
#define LED_HEX(h) ((struct led_rgb){ .r = ((h) >> 16) & 0xFF, .g = ((h) >> 8) & 0xFF, .b = (h) & 0xFF })

/* ---- 3. Battery status (main UI) ----------------------------------------------------- */

/* Battery gauge: pct 0–100 → 0–4 LEDs (1–25 % = 1, 26–50 % = 2, 51–75 % = 3, 76–100 % = 4).
 * Static, one 8 ms frame. battery_show(0, LED_HEX(0)) turns all LEDs off. */
void battery_show(int pct, struct led_rgb color);

/* One charging cycle (~3 s, blocking): the current level stays solid while the rest fill in
 * with an eased front, hold at full, then fade back. Call in a loop; already full → steady. */
void battery_charging(int pct, struct led_rgb color);

/* battery_show(60, LED_HEX(0x00FF00));
 * while (1) battery_charging(pct, LED_HEX(0xFF7800)); */

/* ---- 4. Raw control ------------------------------------------------------------------ */

void update_color(struct led_rgb colors[static NUM_LEDS]);   // one color per LED, sent as-is

/* ---- 5. Animation: bounce ------------------------------------------------------------ */

struct bounce_cfg {
	struct led_rgb color;           /* default: white (200) */
	const struct led_rgb *colors;   /* optional: one color per LED (NUM_LEDS entries), replaces .color */
	int32_t (*ease)(int32_t u);     /* default: ease_in_out */
	uint16_t ms;                    /* one-way trip time, default: 1000 */
};

void bounce_run(struct bounce_cfg c);   // blocking, 2 × .ms; call through bounce(...)

/* bounce();  bounce(.ease = ease_spring, .color = { .b = 255 }, .ms = 600);
 * per-LED colors: bounce(.colors = (const struct led_rgb[NUM_LEDS]){
 *         LED_HEX(0xFF0000), LED_HEX(0xFFFF00), LED_HEX(0x00FF00), LED_HEX(0x0000FF) }); */
#define bounce(...) bounce_run((struct bounce_cfg){ __VA_ARGS__ })

/* Motion curves for .ease, fixed point (no FPU on the G030, soft float costs ~2.5 KB):
 * u = trip progress 0..FX_ONE → position 0..FX_ONE (spring overshoots past FX_ONE).
 * ease_spring still uses expf/cosf internally (~5 KB, only linked if used). */
#define FX_ONE 1024
int32_t ease_linear(int32_t u);
int32_t ease_in_out(int32_t u);
int32_t ease_spring(int32_t u);

/* ---- 6. Case status patterns (non-blocking) ------------------------------------------ */

/* One row of the pattern table per case state; CHARGE has one row per battery level
 * (LED_PAT_CHARGE_0 + enum batt_level). Colors and blink rates live in led_fx.c. */
enum led_pattern {
	LED_PAT_OFF = 0,        /* nothing lit (boot, before the first state) */
	LED_PAT_CONNECTED,      /* SYNC, ble connected / transfer complete: solid blue */
	LED_PAT_BLE_INIT,       /* SYNC, ble off / init / unknown: slow blue blink */
	LED_PAT_CHARGE_0,       /* DOCKED/CHARGE, < 25 % */
	LED_PAT_CHARGE_25,
	LED_PAT_CHARGE_50,
	LED_PAT_CHARGE_75,
	LED_PAT_CHARGE_100,
	LED_PAT_CLEANING,       /* CLEAN */
	LED_PAT_READY,          /* DONE */
	LED_PAT_ERROR,          /* ERROR */
	LED_PAT_BLE_ADVERTISING, /* SYNC, ble advertising: fast blue blink */
	LED_PAT_BLE_TRANSFERRING, /* SYNC, ble transferring: blue bounce */
	LED_PAT_IDLE,           /* IDLE: white bounce */
	LED_PAT_COUNT
};

/* Never blocks: records the pattern and wakes the LED thread (started by led_fx_init()),
 * which draws it with the functions above: static gauge, blink, battery_charging() or
 * bounce(). A new pattern shows at the end of the running animation cycle (<= ~3 s). */
void led_set(enum led_pattern p);
