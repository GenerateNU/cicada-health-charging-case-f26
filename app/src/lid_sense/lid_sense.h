#pragma once

#include <stdbool.h>

/*
 * lid_sense: tells you whether the case lid is open or closed. It is the only code that
 * touches PA0 (LID_HALL_N).
 *
 * The lid sensor is a DRV5033 Hall sensor on J4, reaching the MCU on PA0. You get the
 * state two ways:
 *   - ask any time with lid_is_closed()
 *   - or be told automatically: lid_init() takes a function that is called on every change
 *
 * UV safety: on any PA0 edge where the pin reads open, the interrupt turns UV off at once
 * (uv_set(false), hw.c), before the debounce and before any event is posted. The UV LEDs
 * are also cut off in hardware (Q1) whenever the lid is open.
 */

/* Your function that gets told about lid changes. `closed` is true when the lid shut.
 *
 * It runs in INTERRUPT context (a k_timer expiry), so it may ONLY post an event, e.g.
 * event_post(EVT_LID_CLOSED, 0) with K_NO_WAIT. It must not change state, block, sleep,
 * print at length, or touch other drivers (no chg_set, no LED, no ADC). */
typedef void (*lid_cb_t)(bool closed);

/*
 * Call once at startup. Sets up PA0 and its interrupt, and remembers `cb`.
 * After this, `cb` runs every time the lid opens or closes, LID_DEBOUNCE_MS (5 ms) after
 * the last edge. Each reported change alternates (never two "open" in a row). An open
 * shorter than the debounce, seen while the lid was reported closed, is still reported:
 * as open then closed, because the interrupt already turned UV off.
 * Pass NULL if you only want lid_is_closed(). Returns 0 on success.
 */
int lid_init(lid_cb_t cb);

/* True if the lid is closed right now (raw pin, not debounced). If the pin can't be read,
 * it says open (safer for UV). Safe from interrupts. */
bool lid_is_closed(void);
