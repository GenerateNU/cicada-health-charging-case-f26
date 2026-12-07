/*
 * hw: UV enable (PA11 UV_PWM).
 * The lid (PA0) is owned by lid_sense, which also cuts UV from its ISR via uv_set(false).
 * Charge enable is in chg_pins. PA1 (DEV_SENSE_N on the PCB) is not used: the retainer's
 * presence comes from its UART frames (states.c).
 */
#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include "hw.h"
#include "lid_sense.h"

#define USER_NODE DT_PATH(zephyr_user)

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

int hw_init(void)
{
#if HAS_UV
	if (!gpio_is_ready_dt(&uv) ||
	    gpio_pin_configure_dt(&uv, GPIO_OUTPUT_INACTIVE) != 0) {  /* low since PRE_KERNEL_1 */
		return -EIO;
	}
#else
	printk("HW: no uv-en-gpios in devicetree, UV disabled\n");
#endif
	return 0;
}
