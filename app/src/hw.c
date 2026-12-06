/*
 * hw: case GPIOs (lid, device presence, UV enable, charge enable).
 *
 * Lid and presence share one ISR and one debounce k_timer. The lid ISR also
 * turns UV off directly the moment the lid reads open, so that never waits on
 * the event queue or the debounce.
 */
#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include "hw.h"
#include "events.h"

#define DEBOUNCE_MS 30

#define USER_NODE DT_PATH(zephyr_user)

/* Active level is in the devicetree: 1 = lid closed / device present / UV on / charge on */
static const struct gpio_dt_spec lid = GPIO_DT_SPEC_GET(USER_NODE, lid_hall_gpios);
static const struct gpio_dt_spec dev = GPIO_DT_SPEC_GET(USER_NODE, dev_sense_gpios);
/* TODO(hw): UV enable pin is not in chg_case.dts yet. Until `uv-en-gpios` is added to
 * zephyr,user, uv_set() does nothing and hw_init() warns. */
#define HAS_UV DT_NODE_HAS_PROP(USER_NODE, uv_en_gpios)
#if HAS_UV
static const struct gpio_dt_spec uv  = GPIO_DT_SPEC_GET(USER_NODE, uv_en_gpios);
#endif
static const struct gpio_dt_spec chg = GPIO_DT_SPEC_GET(USER_NODE, chg_en_gpios);

static struct gpio_callback input_cb;

/* Last values posted, so only real changes become events. Start as "open, absent":
 * the first debounce after boot then reports a closed lid / present device. */
static bool lid_closed_reported;
static bool dev_present_reported;

bool lid_is_closed(void)     { return gpio_pin_get_dt(&lid) == 1; }
bool device_is_present(void) { return gpio_pin_get_dt(&dev) == 1; }

void uv_set(bool on)
{
#if HAS_UV
	/* Interlock: never turn UV on with the lid open, whatever the caller thinks. */
	gpio_pin_set_dt(&uv, on && lid_is_closed());
#else
	ARG_UNUSED(on);
#endif
}

void charge_power_set(bool on)
{
	gpio_pin_set_dt(&chg, on);
}

static void debounce_expiry(struct k_timer *t)
{
	ARG_UNUSED(t);
	bool closed = lid_is_closed();
	bool present = device_is_present();

	if (!closed) {
		uv_set(false);
	}
	if (closed != lid_closed_reported) {
		lid_closed_reported = closed;
		event_post(closed ? EVT_LID_CLOSED : EVT_LID_OPENED, 0);
	}
	if (present != dev_present_reported) {
		dev_present_reported = present;
		event_post(present ? EVT_DEVICE_DETECTED : EVT_DEVICE_REMOVED, 0);
	}
}
static K_TIMER_DEFINE(debounce_timer, debounce_expiry, NULL);

static void input_isr(const struct device *port, struct gpio_callback *cb, uint32_t pins)
{
	ARG_UNUSED(port); ARG_UNUSED(cb);

	if ((pins & BIT(lid.pin)) && !lid_is_closed()) {
		uv_set(false);                       /* safety: immediate, no queue */
	}
	k_timer_start(&debounce_timer, K_MSEC(DEBOUNCE_MS), K_NO_WAIT);
}

int hw_init(void)
{
	int ret = 0;

	if (!gpio_is_ready_dt(&lid) || !gpio_is_ready_dt(&dev) || !gpio_is_ready_dt(&chg)) {
		return -ENODEV;
	}

	/* Outputs first, both off */
#if HAS_UV
	ret |= gpio_pin_configure_dt(&uv, GPIO_OUTPUT_INACTIVE);
#else
	printk("HW: no uv-en-gpios in devicetree, UV disabled\n");
#endif
	ret |= gpio_pin_configure_dt(&chg, GPIO_OUTPUT_INACTIVE);

	ret |= gpio_pin_configure_dt(&lid, GPIO_INPUT);
	ret |= gpio_pin_configure_dt(&dev, GPIO_INPUT);
	ret |= gpio_pin_interrupt_configure_dt(&lid, GPIO_INT_EDGE_BOTH);
	ret |= gpio_pin_interrupt_configure_dt(&dev, GPIO_INT_EDGE_BOTH);

	/* lid (PA0) and dev-sense (PA1) are both on GPIOA: one callback */
	BUILD_ASSERT(DT_SAME_NODE(DT_GPIO_CTLR(USER_NODE, lid_hall_gpios),
				  DT_GPIO_CTLR(USER_NODE, dev_sense_gpios)),
		     "lid and dev-sense must share a port for the single callback");
	gpio_init_callback(&input_cb, input_isr, BIT(lid.pin) | BIT(dev.pin));
	ret |= gpio_add_callback_dt(&lid, &input_cb);

	/* Report the initial lid/presence state through the normal path */
	k_timer_start(&debounce_timer, K_MSEC(DEBOUNCE_MS), K_NO_WAIT);

	return ret ? -EIO : 0;
}
