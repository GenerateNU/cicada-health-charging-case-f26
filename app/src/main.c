/*
 * Charging case firmware.
 *
 * Threads:
 *   main  (prio 5): state machine, the only consumer of the event queue (states.c)
 *   uart  (prio 4): parses retainer frames from the RX ring buffer (uart.c)
 *   led   (prio 6): draws the LED pattern table, incl. blocking animations (led_fx.c)
 */
#include <zephyr/kernel.h>
#include "hw.h"
#include "events.h"
#include "lid_sense.h"
#include "uart.h"
#include "led_fx.h"
#include "states.h"
#include "chg_pins.h"
#include "usbc_sense.h"

/* Debounced lid change, from lid_sense's timer interrupt: only post (see lid_sense.h).
 * UV was already cut in the PA0 ISR if the lid read open. */
static void lid_changed(bool closed)
{
	event_post(closed ? EVT_LID_CLOSED : EVT_LID_OPENED, 0);
}

int main(void)
{
	bool init_ok = true;

	printk("--------- BOOTING CHARGING CASE ---------\n");

	/* UV (PA11) and presence first: lid_sense's ISR uses uv_set(). */
	printk("HW: initializing presence/UV GPIO...\n");
	if (hw_init() != 0) {
		printk("HW: presence/UV GPIO init failed\n");
		init_ok = false;
	} else {
		printk("HW: OK\n");
	}

	printk("LID: initializing Hall sensor (PA0)...\n");
	if (lid_init(lid_changed) != 0) {
		if (SKIP_CLEAN) {
			/* CLEAN (the only user of the lid) is skipped: warn and carry on */
			printk("WARN: LID: Hall sensor (PA0) init failed, ignoring lid\n");
		} else {
			printk("LID: Hall sensor (PA0) init failed\n");
			init_ok = false;
		}
	} else {
		printk("LID: OK\n");
	}

	/* Charge output starts off (chg_init configures EN inactive). Both share ADC1. */
	printk("CHG: initializing charge output / IMON...\n");
	if (chg_init() != 0) {
		printk("CHG: charge output / IMON not ready\n");
		init_ok = false;
	} else {
		printk("CHG: OK\n");
	}

	printk("USBC: initializing CC sense...\n");
	if (usbc_init() != 0) {
		printk("USBC: CC sense not ready\n");
		init_ok = false;
	} else {
		printk("USBC: OK\n");
	}

	printk("LED: initializing strip...\n");
	if (led_fx_init() != 0) {
		printk("LED: strip not ready\n");
	} else {
		printk("LED: OK\n");
	}

	printk("UART: initializing retainer link...\n");
	if (case_uart_init() != 0) {
		printk("UART: init failed, retainer status unavailable\n");
	} else {
		printk("UART: OK\n");
	}

	printk("INIT: %s, starting state machine\n", init_ok ? "all OK" : "FAILED");

	sm_run(init_ok);   /* never returns; starts in ERROR if !init_ok */
	return 0;
}
