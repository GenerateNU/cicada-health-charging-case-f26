#pragma once

#include <stdbool.h>

/*
 * lid_sense: tells you whether the case lid is open or closed.
 *
 * The lid sensor plugs into J4 (a DRV5033 Hall sensor or a microswitch) and reaches the MCU
 * on PA0. You get the state two ways:
 *   - ask any time with lid_is_closed()
 *   - or be told automatically: lid_init() takes a function that is called on every change
 *
 * The UV LEDs are also cut off in hardware (Q1) whenever the lid is open, so this module is
 * not the only thing keeping UV off.
 */

/* Your function that gets told about lid changes. `closed` is true when the lid shut. */
typedef void (*lid_cb_t)(bool closed);

/*
 * Call once at startup. Sets up PA0 and its interrupt, and remembers `cb`.
 * After this, `cb` runs by itself every time the lid opens or closes (about 20 ms later,
 * once the signal stops bouncing). Pass NULL if you only want lid_is_closed().
 * `cb` runs in Zephyr's system workqueue, not inside the interrupt, so it may call other
 * drivers (e.g. chg_set, update_color). Keep it quick: no long delays or animations in it.
 * Returns 0 on success.
 */
int lid_init(lid_cb_t cb);

/* True if the lid is closed right now. If the pin can't be read, it says open (safer for UV). */
bool lid_is_closed(void);
