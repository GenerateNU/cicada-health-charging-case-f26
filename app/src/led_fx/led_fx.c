/*
 * led_fx: status-LED effects for the CHG_CASE WS2812B chain (UV_LID D1–D4).
 * API in led_fx.h. Strip comes from devicetree node label `led_strip`
 * (worldsemi,ws2812-spi on SPI1, see boards/cicada/chg_case/chg_case.dts).
 *
 * Note: SPI1 runs half-duplex TX-only (duplex = <SPI_HALF_DUPLEX> in chg_case.dts).
 * Full-duplex hangs waiting for RXNE because no SCK pin is assigned. PA1 stays unassigned
 * (DEV_SENSE_N on the PCB, unused).
 */
#include <math.h>
#include <stdlib.h>
#include <zephyr/kernel.h>
#include "led_fx.h"

/* Tuning knobs */

#define SUB        50     /* position resolution: sub-steps per LED */
#define WIDTH      120    /* glow radius in sub-steps (50 = 1 LED) */
#define FRAME_MS   8      /* frame period; >280 µs needed for WS2812B latch */
#define DAMPING    5.0f   /* spring: 2 = loose, 10 = firm */
#define WOBBLES    3.0f   /* spring: wobbles per trip */

/* Motion curves, fixed point: u = trip progress 0..FX_ONE → glow position 0..FX_ONE
 * (spring overshoots). Integer only, so no soft-float library is linked. */
int32_t ease_linear(int32_t u) { return u; }
int32_t ease_in_out(int32_t u)                                  /* smoothstep */
{
	int32_t uu = u * u / FX_ONE;                                /* <= FX_ONE: no overflow */

	return uu * (3 * FX_ONE - 2 * u) / FX_ONE;
}
/* ponytail: soft-float expf/cosf add ~5 KB flash on M0+ (only linked if ease_spring is used);
 * swap for a lookup table if it is ever needed */
int32_t ease_spring(int32_t u)
{
	float f = (float)u / FX_ONE;

	return (int32_t)(FX_ONE * (1 - expf(-DAMPING * f) * cosf(WOBBLES * 2 * 3.14159f * f)));
}

static const struct device *const strip = DEVICE_DT_GET(STRIP_NODE);
static struct led_rgb pixels[NUM_LEDS];

extern const k_tid_t led_fx_tid;    /* K_THREAD_DEFINE at the end of this file */

int led_fx_init(void)
{
	if (!device_is_ready(strip)) {
		return -ENODEV;
	}
	k_thread_start(led_fx_tid);
	return 0;
}

/* Blocking: one round trip (out + back) takes 2 * c.ms.
 * ponytail: blocks the caller; run from its own thread once case logic (UV, lid) lands. */
void bounce_run(struct bounce_cfg c)
{
	/* zero/omitted field → default */
	if (!c.color.r && !c.color.g && !c.color.b) {
		c.color = (struct led_rgb){ .r = 200, .g = 200, .b = 200 };
	}
	if (!c.ease) c.ease = ease_in_out;
	if (!c.ms)   c.ms = 1000;

	const int span = (NUM_LEDS - 1) * SUB;   /* first LED → last, in sub-steps */
	const int steps = c.ms / FRAME_MS;

	for (int trip = 0; trip < 2; trip++) {                       /* 0 = out, 1 = back */
		for (int s = 0; s <= steps; s++) {
			int32_t e = c.ease(s * FX_ONE / steps);
			int pos = (trip ? FX_ONE - e : e) * span / FX_ONE;   /* glow center */

			/* refill every frame: led_strip_update_rgb() may overwrite pixels */
			for (int i = 0; i < NUM_LEDS; i++) {
				int d = abs(i * SUB - pos);                       /* distance to glow center */
				int b = d >= WIDTH ? 0 : 255 * (WIDTH - d) * (WIDTH - d) / (WIDTH * WIDTH);   /* squared falloff */

				struct led_rgb col = c.colors ? c.colors[i] : c.color;   /* per-LED or one color */

				pixels[i] = (struct led_rgb){
					.r = col.r * b / 255,
					.g = col.g * b / 255,
					.b = col.b * b / 255,
				};
			}
			led_strip_update_rgb(strip, pixels, NUM_LEDS);
			k_msleep(FRAME_MS);
		}
	}
}

void update_color(struct led_rgb colors[static NUM_LEDS]){
	led_strip_update_rgb(strip, colors, NUM_LEDS);
}

/* Battery gauge */

#define CHG_FILL_MS  2000   /* charging: current level → full */
#define CHG_HOLD_MS  500    /* charging: hold full */
#define CHG_FADE_MS  400    /* charging: fade back to current level */

/* LEDs lit for a battery level: 0 % → 0, 1–25 % → 1, 26–50 % → 2, 51–75 % → 3, 76–100 % → 4 */
static int battery_lit(int pct)
{
	return (CLAMP(pct, 0, 100) * NUM_LEDS + 99) / 100;
}

/* b = 0..FX_ONE, squared so fades look even to the eye */
static struct led_rgb dim(struct led_rgb c, int32_t b)
{
	b = b * b / FX_ONE;
	return (struct led_rgb){ .r = c.r * b / FX_ONE, .g = c.g * b / FX_ONE,
				 .b = c.b * b / FX_ONE };
}

/* One frame: LEDs below `lit` solid; LED i above that at (p - i) clamped to 0..1, times `fade`.
 * p = fill front position in LEDs and fade = 0..1, both in FX_ONE units. */
static void gauge_frame(struct led_rgb c, int lit, int32_t p, int32_t fade)
{
	for (int i = 0; i < NUM_LEDS; i++) {
		pixels[i] = i < lit ? c : dim(c, CLAMP(p - i * FX_ONE, 0, FX_ONE) * fade / FX_ONE);
	}
	led_strip_update_rgb(strip, pixels, NUM_LEDS);
	k_msleep(FRAME_MS);
}

void battery_show(int pct, struct led_rgb color)
{
	gauge_frame(color, battery_lit(pct), 0, 0);
}

void battery_charging(int pct, struct led_rgb color)
{
	const int lit = battery_lit(pct);
	int n = CHG_FILL_MS / FRAME_MS;

	for (int s = 0; s <= n; s++) {      /* fill: front eases from current level to the top */
		gauge_frame(color, lit, lit * FX_ONE + ease_in_out(s * FX_ONE / n) * (NUM_LEDS - lit),
			    FX_ONE);
	}
	k_msleep(CHG_HOLD_MS);
	n = CHG_FADE_MS / FRAME_MS;
	for (int s = 0; s <= n; s++) {      /* fade the added LEDs back out, ready to repeat */
		gauge_frame(color, lit, NUM_LEDS * FX_ONE, FX_ONE - ease_in_out(s * FX_ONE / n));
	}
}

/* Case status patterns: one table row per state, drawn by the LED thread with the
 * functions above. Blue belongs to SYNC only (the wearable's Bluetooth state). */

enum led_anim {
	ANIM_STATIC,    /* battery_show(pct, color), blinking if blink_ms */
	ANIM_CHARGING,  /* battery_charging(pct, color), one ~3 s cycle per loop */
	ANIM_BOUNCE,    /* bounce(.color), one ~2 s round trip per loop */
};

struct led_pat {
	struct led_rgb color;
	uint8_t pct;            /* gauge level: 0 = no LEDs, 100 = all */
	uint8_t anim;           /* enum led_anim */
	uint16_t blink_ms;      /* ANIM_STATIC only: 0 = solid, else on/off half period */
};

static const struct led_pat pats[LED_PAT_COUNT] = {
	[LED_PAT_OFF]        = { LED_HEX(0x000000), 0,   ANIM_STATIC,   0   },
	[LED_PAT_CONNECTED]  = { LED_HEX(0x0000FF), 100, ANIM_STATIC,   0   },  /* blue */
	[LED_PAT_BLE_INIT]   = { LED_HEX(0x0000FF), 100, ANIM_STATIC,   1000 },  /* slow blue blink */
	[LED_PAT_CHARGE_0]   = { LED_HEX(0xFF7800), 10,  ANIM_CHARGING, 0   },  /* orange */
	[LED_PAT_CHARGE_25]  = { LED_HEX(0xFF7800), 25,  ANIM_CHARGING, 0   },
	[LED_PAT_CHARGE_50]  = { LED_HEX(0xFF7800), 50,  ANIM_CHARGING, 0   },
	[LED_PAT_CHARGE_75]  = { LED_HEX(0xFF7800), 75,  ANIM_CHARGING, 0   },
	[LED_PAT_CHARGE_100] = { LED_HEX(0xFF7800), 100, ANIM_STATIC,   0   },  /* full: steady */
	[LED_PAT_CLEANING]   = { LED_HEX(0x6000FF), 0,   ANIM_BOUNCE,   0   },  /* UV violet */
	[LED_PAT_READY]      = { LED_HEX(0x00FF00), 100, ANIM_STATIC,   0   },  /* green */
	[LED_PAT_ERROR]      = { LED_HEX(0xFF0000), 100, ANIM_STATIC,   500 },  /* red blink */
	[LED_PAT_BLE_ADVERTISING]  = { LED_HEX(0x0000FF), 100, ANIM_STATIC, 250 },  /* fast blue blink */
	[LED_PAT_BLE_TRANSFERRING] = { LED_HEX(0x0000FF), 0,   ANIM_BOUNCE, 0   },  /* blue bounce */
	[LED_PAT_IDLE]       = { LED_HEX(0xC8C8C8), 0,   ANIM_BOUNCE,   0   },  /* white bounce */
};

#define LED_STACK_SIZE 768
#define LED_PRIORITY   6        /* lowest app priority: never delays the state machine */

static atomic_t led_want = ATOMIC_INIT(LED_PAT_OFF);
static K_SEM_DEFINE(led_wake, 0, 1);

void led_set(enum led_pattern p)
{
	if (p < LED_PAT_COUNT && atomic_set(&led_want, p) != p) {
		k_sem_give(&led_wake);
	}
}

static void led_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1); ARG_UNUSED(p2); ARG_UNUSED(p3);
	int shown = -1;
	bool on = false;

	bounce();   /* startup: one white round trip, 2 s; a led_set() meanwhile shows after it */

	while (1) {
		int p = atomic_get(&led_want);
		const struct led_pat *pat = &pats[p];

		/* A new pattern starts in the "on" phase; only blinking ones alternate. Solid must
		 * stay on: a led_set() during an animation leaves led_wake given, so the wait
		 * below returns at once and this loop runs again with the same pattern. */
		on = (p != shown || !pat->blink_ms) ? true : !on;
		shown = p;

		switch (pat->anim) {
		case ANIM_CHARGING:
			battery_charging(pat->pct, pat->color);
			break;
		case ANIM_BOUNCE:
			bounce(.color = pat->color);
			break;
		default:
			battery_show(on ? pat->pct : 0, pat->color);
			/* blink: wake for the next phase, or on led_set(); solid: only on led_set() */
			k_sem_take(&led_wake, pat->blink_ms ? K_MSEC(pat->blink_ms) : K_FOREVER);
			break;
		}
	}
}

K_THREAD_DEFINE(led_fx_tid, LED_STACK_SIZE, led_thread, NULL, NULL, NULL,
		LED_PRIORITY, 0, SYS_FOREVER_MS);   /* started by led_fx_init() */
