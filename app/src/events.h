#ifndef EVENTS_H
#define EVENTS_H

#include <stdint.h>

/* Every input to the state machine is one of these, posted to one k_msgq.
 * ISRs and timer callbacks only post; the main thread is the only consumer. */
enum event_id {
	EVT_NONE = 0,

	/* hw.c (debounced GPIO) */
	EVT_LID_OPENED,
	EVT_LID_CLOSED,
	EVT_DEVICE_DETECTED,
	EVT_DEVICE_REMOVED,

	/* uart_link.c */
	EVT_UART_RX,        /* ISR: bytes waiting in the ring buffer (main thread parses) */
	EVT_FRAME,          /* main thread: one valid frame; .chg = enum charge_state, .batt = enum batt_level */

	/* timers (.arg = generation, so a stale expiry from an earlier state is ignored) */
	EVT_STATE_TIMEOUT,  /* CONNECT: no "charging" frame; CLEAN: UV time done; ERROR: 10 min */
	EVT_LINK_TIMEOUT,   /* CONNECT/CHARGE: no valid frame for LINK_TIMEOUT_S */
	EVT_LED_TICK,       /* led.c blink timer */
};

struct event {
	uint8_t id;     /* enum event_id */
	uint8_t arg;    /* timer generation */
	uint8_t chg;    /* EVT_FRAME only */
	uint8_t batt;   /* EVT_FRAME only */
};

/* Safe from ISRs. Never blocks: returns -ENOMSG (and logs) if the queue is full. */
int event_post(uint8_t id, uint8_t arg);
int event_post_full(const struct event *e);

#endif
