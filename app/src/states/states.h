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

/* IDLE GATE BYPASS (bench only): IDLE probes (pulses VIN) without waiting for a USB-C
 * rating > 0, and the USB-C no-source guard is off. Set to 0 for normal behavior. */
#define SKIP_IDLE_GATE 0

/* IDLE VIN ON (bench): IDLE holds VIN (5 V on J5) on instead of pulsing it every
 * PROBE_PERIOD_MS, with the source + current guards running like the other VBUS-on
 * states. Still needs a USB-C rating > 0 unless SKIP_IDLE_GATE. After an ERROR hold
 * (block_reconnect) IDLE goes back to pulsing until the retainer is gone, so a fault
 * doesn't get its 5 V straight back. Set to 0 for the normal VIN probe. */
#define IDLE_VIN_ON 1

/* LISTEN ONLY (debug): the state machine never runs, so charging and UV stay off and
 * the debug console (USART2) shows only what the retainer sends on USART1: the
 * UART RX / UART FRAME lines from uart.c, logged even with UART_DEBUG 0.
 * Set to 0 for normal operation. */
#define LISTEN_ONLY 0

/* CHG PULSE (bench): the state machine never runs. VIN (5 V on J5) is on for
 * CHG_PULSE_ON_MS, off for CHG_PULSE_OFF_MS, forever, with no source or current guard
 * (only the eFuse's own limit). Retainer frames are logged as in LISTEN_ONLY. For
 * power-cycling a potted retainer (restarts its charger). LISTEN_ONLY wins if both
 * are set. Set to 0 for normal operation. */
#define CHG_PULSE 0
#define CHG_PULSE_ON_MS  2000
#define CHG_PULSE_OFF_MS 1000
#define CHG_PULSE_IMON_MS 100   /* IMON print period while on */

/* CHG HOLD (bench): like CHG_PULSE, but VIN stays on and IMON prints every
 * CHG_HOLD_IMON_MS (0 = back to back, each read takes tens of ms). For trickle-charging a flat retainer overnight and watching the
 * current trend. No guards. CHG_PULSE wins if both are set. Set to 0 for normal. */
#define CHG_HOLD 0
#define CHG_HOLD_IMON_MS 0

/* Case state machine (Zephyr SMF, flat). Inputs arrive only as events (events.h)
 * on one queue; sm_run() is the single consumer and the only code that changes state. */

enum case_state {
	STATE_IDLE = 0,     /* UV off, charging off except a short VIN pulse every 5 s, white bounce;
			     * any valid frame -> DOCKED */
	STATE_DOCKED,       /* VBUS on, orange gauge; ble init..transferring -> SYNC, transfer
			     * complete or ble off for 30 s -> CHARGE */
	STATE_SYNC,         /* VBUS on, LED follows ble; upload done/failed or 5 min -> CHARGE */
	STATE_CHARGE,       /* VBUS on, orange gauge; full -> CLEAN */
	STATE_CLEAN,        /* charged; VBUS on, UV on while lid closed (skipped: SKIP_CLEAN) */
	STATE_DONE,         /* VBUS on, green; no frame for 15 s -> IDLE */
	STATE_ERROR,        /* red; VBUS off only for the case's own power faults */
	STATE_COUNT
};

/* Explicit values: these codes are printed and read off the console. */
enum case_error {
	CASE_ERR_NONE = 0,
	CASE_ERR_LID_OPEN_DURING_UV = 1, /* no timeout: lid closed -> CLEAN (full UV cycle) */
	CASE_ERR_WEARABLE = 2,          /* CHG_ERROR frame (or ERR_PMIC); VBUS stays on */
	CASE_ERR_LINK_TIMEOUT = 5,      /* DOCKED/SYNC: pulled out (no frame for PULLOUT_S) */
	CASE_ERR_OVERCURRENT = 6,       /* VBUS on: CHG_IMON above the overcurrent limit */
	CASE_ERR_IMON = 7,              /* VBUS on: CHG_IMON ADC read failing */
	CASE_ERR_NO_SOURCE = 8,         /* VBUS on: USB-C reads 0 / -EIO (bad cable/source) */
	CASE_ERR_INIT = 9,              /* boot: hw/chg/usbc (and lid if !SKIP_CLEAN) init failed; latched until reset */
};

/* Runs the state machine forever on the calling thread. init_ok = false starts in
 * ERROR (CASE_ERR_INIT) and stays there. */
void sm_run(bool init_ok);

#endif
