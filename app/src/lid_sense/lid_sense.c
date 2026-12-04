/*
 * lid_sense: lid open/closed for the CHG_CASE board. API and usage in lid_sense.h.
 *
 * Hardware: PA0 = LID_HALL_N. The sensor pulls it low when the lid is closed (magnet near).
 * The devicetree marks the pin GPIO_ACTIVE_LOW, so a read of 1 means "closed".
 * With J4 unplugged, R7 pulls the line high, so it reads "open".
 *
 * How a change reaches your callback:
 *   lid moves → PA0 edge → interrupt (lid_isr) → wait LID_DEBOUNCE_MS with no new edges
 *   → read the pin (lid_work_fn) → if it changed, call your callback.
 * A bouncing microswitch gives several edges; each one restarts the wait, so you get one call.
 */
#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include "lid_sense.h"

#define LID_DEBOUNCE_MS 20   /* for a microswitch; a Hall sensor doesn't bounce, 1–5 ms is fine */

static const struct gpio_dt_spec lid = GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), lid_hall_gpios);
static struct gpio_callback lid_gpio_cb;    /* links our interrupt handler to PA0 */
static struct k_work_delayable lid_work;    /* the "read it after the bounce settles" job */
static lid_cb_t user_cb;                    /* the function passed to lid_init() */
static bool last_closed;                    /* state we last reported, to skip non-changes */

bool lid_is_closed(void)
{
	return gpio_pin_get_dt(&lid) == 1;      /* <0 (read error) counts as open */
}

/* Runs in the system workqueue once the pin has been quiet for LID_DEBOUNCE_MS. */
static void lid_work_fn(struct k_work *work)
{
	bool closed = lid_is_closed();

	if (closed != last_closed) {
		last_closed = closed;
		if (user_cb) {
			user_cb(closed);
		}
	}
}

/* The interrupt itself: keep it tiny, just (re)start the debounce wait. */
static void lid_isr(const struct device *port, struct gpio_callback *cb, uint32_t pins)
{
	k_work_reschedule(&lid_work, K_MSEC(LID_DEBOUNCE_MS));
}

int lid_init(lid_cb_t cb)
{
	if (!gpio_is_ready_dt(&lid) || gpio_pin_configure_dt(&lid, GPIO_INPUT)) {
		return -ENODEV;
	}

	user_cb = cb;
	last_closed = lid_is_closed();          /* starting state, so the first change is real */
	k_work_init_delayable(&lid_work, lid_work_fn);

	gpio_init_callback(&lid_gpio_cb, lid_isr, BIT(lid.pin));
	if (gpio_add_callback_dt(&lid, &lid_gpio_cb)) {
		return -EIO;
	}
	return gpio_pin_interrupt_configure_dt(&lid, GPIO_INT_EDGE_BOTH);   /* open and close */
}
