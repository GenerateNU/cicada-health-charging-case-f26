#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Charge output to the retainer pogo pins (J5 pin 3) through U6 TPS259631, plus its
 * current monitor CHG_IMON. See README.md "Charge pins" for specs and calibration. */

int chg_init(void);              // called once (GPIO + ADC), 0 -> ok; output starts off

void chg_set(bool on);           // EFUSE_CHG_EN: 5 V on J5 pin 3
bool chg_is_on(void);

/* CHG_IMON reading, averaged over CHG_IMON_SAMPLES ADC reads (blocks for tens of ms).
 * Returns 1/100 ADC counts (12-bit, 0–409500), or <0 on read error.
 * Only meaningful while chg_is_on(): disabled, it reads ~1–2 counts no matter the load. */
int32_t chg_imon_raw100(void);

int32_t chg_imon_mv(int32_t raw100);   // raw100 → mV at PA12
int32_t chg_imon_ua(int32_t raw100);   // raw100 → calibrated µA (0 while off or below the offset floor)
