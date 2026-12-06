/*
 * lid_sense: lid open/closed for the CHG_CASE board. API and usage in lid_sense.h.
 *
 * Hardware: PA0 = LID_HALL_N. The DRV5033 pulls it low when the lid is closed (magnet near).
 * The devicetree marks the pin GPIO_ACTIVE_LOW, so a read of 1 means "closed".
 * With J4 unplugged, R7 pulls the line high, so it reads "open".
 *
 * How a change reaches your callback:
 *   lid moves → PA0 edge → interrupt (lid_isr): if the pin reads open, UV off now and
 *   remember "saw open" → wait LID_DEBOUNCE_MS with no new edges (k_timer)
 *   → read the pin (lid_debounce_fn, timer interrupt) → report any change.
 * A Hall sensor has a clean output with no contact bounce; the short debounce only filters
 * noise and the slow edge near the switching point. Every edge restarts the wait, so fast
 * toggling gives one report per settled change.
 */
#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/sys/atomic.h>
#include "lid_sense.h"
#include "hw.h"

#define LID_DEBOUNCE_MS 5    /* Hall sensor: no bounce, just filter noise */

static const struct gpio_dt_spec lid = GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), lid_hall_gpios);
static struct gpio_callback lid_gpio_cb;    /* links our interrupt handler to PA0 */
static lid_cb_t user_cb;                    /* the function passed to lid_init() */
static bool last_closed;                    /* state we last reported, to skip non-changes */
static atomic_t open_seen;                  /* an edge read "open" since the last debounce */

bool lid_is_closed(void)
{
	return gpio_pin_get_dt(&lid) == 1;      /* <0 (read error) counts as open */
}

static void report(bool closed)
{
	last_closed = closed;
	if (user_cb) {
		user_cb(closed);
	}
}

/* Timer interrupt, once the pin has been quiet for LID_DEBOUNCE_MS. */
static void lid_debounce_fn(struct k_timer *t)
{
	ARG_UNUSED(t);
	/* Clear the flag before reading: an edge after this restarts the timer and is
	 * handled on the next run. */
	bool saw_open = atomic_clear(&open_seen);
	bool closed = lid_is_closed();

	/* Opened and closed again inside the window: the ISR already cut UV, so the state
	 * machine must hear about the open too (OPENED, then CLOSED below). */
	if (saw_open && last_closed) {
		report(false);
	}
	if (closed != last_closed) {
		report(closed);
	}
}
static K_TIMER_DEFINE(lid_timer, lid_debounce_fn, NULL);

/* The interrupt itself: UV off on an open reading (GPIO write, no queue, no wait), then
 * (re)start the debounce wait. */
static void lid_isr(const struct device *port, struct gpio_callback *cb, uint32_t pins)
{
	ARG_UNUSED(port); ARG_UNUSED(cb); ARG_UNUSED(pins);

	if (!lid_is_closed()) {
		uv_set(false);
		atomic_set(&open_seen, 1);
	}
	k_timer_start(&lid_timer, K_MSEC(LID_DEBOUNCE_MS), K_NO_WAIT);
}

int lid_init(lid_cb_t cb)
{
	if (!gpio_is_ready_dt(&lid) || gpio_pin_configure_dt(&lid, GPIO_INPUT)) {
		return -ENODEV;
	}

	user_cb = cb;
	last_closed = lid_is_closed();          /* starting state, so the first change is real */

	gpio_init_callback(&lid_gpio_cb, lid_isr, BIT(lid.pin));
	if (gpio_add_callback_dt(&lid, &lid_gpio_cb) ||
	    gpio_pin_interrupt_configure_dt(&lid, GPIO_INT_EDGE_BOTH)) {   /* open and close */
		return -EIO;
	}
	/* A change between the read above and the interrupt going live had no edge to catch
	 * it: run the debounce once, which re-reads the pin and reports any difference. */
	k_timer_start(&lid_timer, K_MSEC(LID_DEBOUNCE_MS), K_NO_WAIT);
	return 0;
}
