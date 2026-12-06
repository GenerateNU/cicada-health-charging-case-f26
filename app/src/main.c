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
#include "uart.h"
#include "led_fx.h"
#include "states.h"

int main(void)
{
	printk("--------- BOOTING CHARGING CASE ---------\n");

	if (hw_init() != 0) {
		printk("HW: GPIO init failed\n");
	}
	if (led_fx_init() != 0) {
		printk("LED: strip not ready\n");
	}
	if (case_uart_init() != 0) {
		printk("UART: init failed, retainer status unavailable\n");
	}

	sm_run();   /* never returns */
	return 0;
}
