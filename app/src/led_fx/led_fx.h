#pragma once

#include <zephyr/drivers/led_strip.h>

#define STRIP_NODE DT_NODELABEL(led_strip)
#define NUM_LEDS   DT_PROP(STRIP_NODE, chain_length)

float ease_linear(float u);
float ease_in_out(float u);
float ease_spring(float u);

struct bounce_cfg {
	struct led_rgb color;      /* default: white (200) */
	float (*ease)(float u);    /* default: ease_in_out */
	uint16_t ms;               /* one-way trip time, default: 1000 */
};


int led_fx_init(void); // called once, 0 -> ok

void bounce_run(struct bounce_cfg c);

void update_color(struct led_rgb colors[static NUM_LEDS]);

/* Battery gauge: pct 0–100 → 0–4 LEDs (1–25 % = 1, 26–50 % = 2, 51–75 % = 3, 76–100 % = 4). */
void battery_show(int pct, struct led_rgb color);       // static, one 8 ms frame

/* One charging cycle (~3 s, blocking): the current level stays solid while the rest fill in
 * with an eased front, hold at full, then fade back. Call in a loop; already full → steady. */
void battery_charging(int pct, struct led_rgb color);

/* 0xRRGGBB → struct led_rgb, e.g. LED_HEX(0xFF7800) */
#define LED_HEX(h) ((struct led_rgb){ .r = ((h) >> 16) & 0xFF, .g = ((h) >> 8) & 0xFF, .b = (h) & 0xFF })

/* battery_show(60, LED_HEX(0x00FF00));
 * while (1) battery_charging(pct, LED_HEX(0xFF7800)); */





/* bounce();  bounce(.ease = ease_spring, .color = { .b = 255 }, .ms = 600); */
#define bounce(...) bounce_run((struct bounce_cfg){ __VA_ARGS__ })