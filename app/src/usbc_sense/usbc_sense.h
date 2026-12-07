#pragma once

/*
 * usbc_sense: how much current the USB-C power source on J9 says it can give.
 *
 * A USB-C source puts a pull-up (Rp) on one CC wire; the breakout's 5.1 kΩ pull-down (Rd)
 * turns that into a voltage on CC1_SENSE (PA5) or CC2_SENSE (PA6). The voltage level is the
 * source's current rating. Only plain USB-C advertising is read here, not USB-PD messages.
 */

int usbc_init(void);   // called once (ADC channels), 0 -> ok

/* Advertised current in mA: 3000, 1500, 500 (default USB: USB 2.0 500 mA / USB 3.x 900 mA),
 * or 0 if no Rp is seen (e.g. a cable without CC). <0 on ADC error. */
int usbc_max_ma(void);
