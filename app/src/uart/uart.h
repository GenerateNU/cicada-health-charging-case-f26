#ifndef CASE_LINK_UART_H
#define CASE_LINK_UART_H

#include <stdbool.h>
#include <stdint.h>

/*
* Case link protocol
*
* Frame (7 bytes, retainer -> case):
*   [0] CASE_LINK_SYNC
*   [1] version   (ignored: any value accepted; still covered by the CRC)
*   [2] battery   (enum batt_level)
*   [3] charge    (enum charge_state)
*   [4] ble       (enum ble_state)
*   [5] error     (ERR_* bitmask)
*   [6] check     low byte of crc16_ccitt(0xFF, &frame[1], 5)
*/

#define CASE_LINK_SYNC      0xA5
#define CASE_LINK_FRAME_LEN 7

enum batt_level {
    BATT_LEVEL_0 = 0,
    BATT_LEVEL_25,
    BATT_LEVEL_50,
    BATT_LEVEL_75,
    BATT_LEVEL_100
};

enum charge_state {
    CHG_NOT_CHARGING = 0,
    CHG_CHARGING,
    CHG_FULL,
    CHG_ERROR
};

enum ble_state {
    BLE_OFF = 0,
    BLE_INIT,
    BLE_ADVERTISING,
    BLE_CONNECTED,
    BLE_TRANSFERRING,
    BLE_TRANSFER_COMPLETE
};

#define ERR_AFE       (1u << 0)
#define ERR_FLASH     (1u << 1)
#define ERR_PMIC      (1u << 2)
#define ERR_BLE       (1u << 3)
#define ERR_WDT_RESET (1u << 4)

/* RX ISR only copies bytes into a ring buffer and wakes the UART thread, which
 * parses frames and posts each valid one as EVT_FRAME (.chg, .batt, .ble).
 * An ERR_PMIC bit is reported as CHG_ERROR. */
int case_uart_init(void);

#endif
