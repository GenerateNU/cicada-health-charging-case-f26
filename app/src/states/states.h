#ifndef STATES_H
#define STATES_H

#include <stdbool.h>

/* UV STUB: the UV light can't work yet, so CLEAN is skipped: every transition to CLEAN
 * goes straight to DONE, and a lid_init() failure is only a warning (main.c), not
 * CASE_ERR_INIT. Set to 0 to bring the CLEAN state (UV cycle) back.
 *
 * TODO before setting this to 0:
 *  - Add a uv_interrupted flag, set whenever UV is cut mid-cycle (lid ISR, src_guard,
 *    etc.), and check it at the UV timeout (clean_run EVT_STATE_TIMEOUT): only go to
 *    DONE if the full UV_CLEAN_TIME_S ran uninterrupted, otherwise restart or fail.
 *  - Give CLEAN a distinct LED pattern while waiting for the lid to close (UV not
 *    started yet), so it can't be confused with LED_PAT_CLEANING (UV running).
 */
#define SKIP_CLEAN 1

/* CONNECT BYPASS: every transition to CONNECT goes straight to CHARGE, so there is no
 * Bluetooth-state LED and no BLUE_HOLD_MS wait. CHARGE still needs frames: no valid
 * frame for LINK_TIMEOUT_S -> CASE_ERR_LINK_TIMEOUT. Set to 0 to bring CONNECT back. */
#define SKIP_CONNECT 0

/* IDLE GATE BYPASS (bench only): IDLE leaves on the first event without waiting for
 * PA1 presence, a USB-C rating > 0, or removal after an error. The device is then
 * treated as always present (no REMOVED / removed-early from PA1) and the USB-C
 * no-source guard is off. Charge output turns on even with nothing seated. UV still
 * needs real presence. Errors return to IDLE only via ERROR_HOLD_S, then retry.
 * Set to 0 for normal behavior. */
#define SKIP_IDLE_GATE 1

/* LISTEN ONLY (debug): the state machine never runs, so charging and UV stay off and
 * the debug console (USART2) shows only what the retainer sends on USART1: the
 * UART RX / UART FRAME lines from uart.c, logged even with UART_DEBUG 0.
 * Set to 0 for normal operation. */
#define LISTEN_ONLY 0

/* Case state machine (Zephyr SMF, flat). Inputs arrive only as events (events.h)
 * on one queue; sm_run() is the single consumer and the only code that changes state. */

enum case_state {
	STATE_IDLE = 0,     /* no device; UV off, charging off */
	STATE_CONNECT,      /* device detected; charging on, waiting for the wearable's frames.
			     * LED off until the first frame, then the wearable's Bluetooth
			     * state (solid blue = connected, slow blue blink = not) for at
			     * least BLUE_HOLD_MS before CHARGE/CLEAN */
	STATE_CHARGE,       /* wearable charging; LED shows battery level (orange gauge) */
	STATE_CLEAN,        /* charged; charging off, UV on while lid closed + device present */
	STATE_DONE,         /* charged + cleaned; "ready" */
	STATE_ERROR,        /* UV and charging off; red */
	STATE_COUNT
};

enum case_error {
	CASE_ERR_NONE = 0,
	CASE_ERR_LID_OPEN_DURING_UV,    /* no timeout: lid closed -> CLEAN (full UV cycle), removed -> IDLE */
	CASE_ERR_WEARABLE,              /* overcharge / error frame */
	CASE_ERR_CHARGE_NOT_STARTED,    /* CONNECT: frames, but never "charging" */
	CASE_ERR_REMOVED_EARLY,         /* device removed during CONNECT or CHARGE */
	CASE_ERR_LINK_TIMEOUT,          /* CONNECT/CHARGE: no valid frame for LINK_TIMEOUT_S */
	CASE_ERR_OVERCURRENT,           /* output on (any state): CHG_IMON above the overcurrent limit */
	CASE_ERR_IMON,                  /* output on (any state): CHG_IMON ADC read failing */
	CASE_ERR_NO_SOURCE,             /* CONNECT/CHARGE/CLEAN: USB-C reads 0 / -EIO (bad cable/source) */
	CASE_ERR_INIT,                  /* boot: hw/chg/usbc (and lid if !SKIP_CLEAN) init failed; latched until reset */
};

/* Runs the state machine forever on the calling thread. init_ok = false starts in
 * ERROR (CASE_ERR_INIT) and stays there. */
void sm_run(bool init_ok);

#endif
