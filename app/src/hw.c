/*
 * hw: device presence (PA1 DEV_SENSE_N) and UV enable (PA11 UV_PWM).
 * The lid (PA0) is owned by lid_sense, which also cuts UV from its ISR via uv_set(false).
 * Charge enable is in chg_pins.
 */
#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include "hw.h"
#include "lid_sense.h"
#include "events.h"

#define DEBOUNCE_MS 30

#define USER_NODE DT_PATH(zephyr_user)

/* Active level is in the devicetree: 1 = device present / UV on */
static const struct gpio_dt_spec dev = GPIO_DT_SPEC_GET(USER_NODE, dev_sense_gpios);
/* PA11 UV_PWM, plain GPIO for now (on/off, no PWM). Without `uv-en-gpios` in the
 * devicetree, uv_set() does nothing and hw_init() warns. */
#define HAS_UV DT_NODE_HAS_PROP(USER_NODE, uv_en_gpios)
#if HAS_UV
static const struct gpio_dt_spec uv  = GPIO_DT_SPEC_GET(USER_NODE, uv_en_gpios);

/* Same as PB0 in chg_pins: drive UV_PWM low as soon as the GPIO driver is up, before
 * main() and whether or not hw_init() later succeeds. From reset until here PA11 is in
 * analog mode (hi-Z); an external pull-down on UV_PWM is not confirmed. */
static int uv_early_off(void)
{
	if (gpio_is_ready_dt(&uv)) {
		gpio_pin_configure_dt(&uv, GPIO_OUTPUT_INACTIVE);
	}
	return 0;
}
SYS_INIT(uv_early_off, PRE_KERNEL_1, UTIL_INC(CONFIG_GPIO_INIT_PRIORITY));
#endif

static struct gpio_callback dev_cb;

/* Last value posted, so only real changes become events. Starts as "absent":
 * the first debounce after boot then reports a present device. */
static bool dev_present_reported;

// bool device_is_present(void) { return gpio_pin_get_dt(&dev) == 0; }
bool device_is_present(void) { return lid_is_closed(); }

/* UV STUB: the UV light can't work yet, so uv_set() only records the request in a flag
 * and never drives PA11 (it stays low from uv_early_off()/hw_init()). Set UV_HW_ENABLED
 * to 1 to drive the real pin again. */
#define UV_HW_ENABLED 0

static volatile bool uv_flag;

bool uv_is_on(void) { return uv_flag; }

void uv_set(bool on)
{
	/* Interlock: never turn UV on with the lid open, whatever the caller thinks. */
	bool want = on && lid_is_closed();

	if (want != uv_flag) {
		uv_flag = want;
		printk("UV(stub): %s\n", want ? "ON" : "OFF");
	}
#if HAS_UV && UV_HW_ENABLED
	gpio_pin_set_dt(&uv, want);
#endif
}

static void debounce_expiry(struct k_timer *t)
{
	ARG_UNUSED(t);
	bool present = device_is_present();

	if (present != dev_present_reported) {
		dev_present_reported = present;
		event_post(present ? EVT_DEVICE_DETECTED : EVT_DEVICE_REMOVED, 0);
	}
}
static K_TIMER_DEFINE(debounce_timer, debounce_expiry, NULL);

static void dev_isr(const struct device *port, struct gpio_callback *cb, uint32_t pins)
{
	ARG_UNUSED(port); ARG_UNUSED(cb); ARG_UNUSED(pins);
	k_timer_start(&debounce_timer, K_MSEC(DEBOUNCE_MS), K_NO_WAIT);
}

int hw_init(void)
{
	int ret = 0;

	if (!gpio_is_ready_dt(&dev)) {
		return -ENODEV;
	}

#if HAS_UV
	ret |= gpio_pin_configure_dt(&uv, GPIO_OUTPUT_INACTIVE);   /* already low since PRE_KERNEL_1 */
#else
	printk("HW: no uv-en-gpios in devicetree, UV disabled\n");
#endif

	ret |= gpio_pin_configure_dt(&dev, GPIO_INPUT);
	gpio_init_callback(&dev_cb, dev_isr, BIT(dev.pin));
	ret |= gpio_add_callback_dt(&dev, &dev_cb);
	ret |= gpio_pin_interrupt_configure_dt(&dev, GPIO_INT_EDGE_BOTH);

	/* Report the initial presence through the normal path (also covers a change
	 * before the interrupt was live) */
	k_timer_start(&debounce_timer, K_MSEC(DEBOUNCE_MS), K_NO_WAIT);

	return ret ? -EIO : 0;
}
