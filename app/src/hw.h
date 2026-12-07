#ifndef HW_H
#define HW_H

#include <stdbool.h>

/* UV enable (PA11) from the devicetree zephyr,user node. The lid (PA0) is in lid_sense.
 * Charge output (PB0 EFUSE_CHG_EN) is owned by chg_pins (chg_set()). There is no
 * presence pin: the state machine detects the retainer from its UART frames. */
int hw_init(void);

/* UV on/off. Never turns on with the lid open (checks lid_is_closed()). Safe from
 * interrupts: lid_sense calls uv_set(false) from the PA0 ISR. */
void uv_set(bool on);

/* UV STUB: uv_set() currently only switches a flag (UV_HW_ENABLED 0 in hw.c).
 * Returns the last state uv_set() applied. */
bool uv_is_on(void);

#endif
