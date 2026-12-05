#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/crc.h>
#include "uart.h"
#include "states.h"

#define RX_GAP_MS   5
#define CASE_UART_NODE DT_ALIAS(case_uart)

static const struct device *uart = DEVICE_DT_GET(CASE_UART_NODE);

static atomic_t rx_enabled;

static uint8_t rx_buf[CASE_LINK_FRAME_LEN];
static uint8_t rx_idx;
static uint32_t rx_last_ms;

static void rx_byte(uint8_t b)
{
    uint32_t now = k_uptime_get_32();

    if (rx_idx > 0 && (now - rx_last_ms) > RX_GAP_MS) {
        rx_idx = 0;                         /* stale partial frame */
    }
    rx_last_ms = now;

    /* Hunt for the start of a frame */
    if (rx_idx == 0 && b != CASE_LINK_SYNC) {
        return;
    }

    rx_buf[rx_idx++] = b;

    if (rx_idx == CASE_LINK_FRAME_LEN) {
        wearable_frame_received(rx_buf, CASE_LINK_FRAME_LEN);
        rx_idx = 0;
    }
}

static void uart_isr(const struct device *dev, void *user_data)
{
    ARG_UNUSED(user_data);
    uint8_t b;

    if (!uart_irq_update(dev)) {
        return;
    }

    while (uart_irq_rx_ready(dev)) {
        if (uart_fifo_read(dev, &b, 1) != 1) {
            break;
        }
        if (atomic_get(&rx_enabled)) {
            rx_byte(b);
        }
    }
}

int case_uart_init(void)
{
    if (!device_is_ready(uart)) {
        printk("CASE UART: device not ready\n");
        return -ENODEV;
    }

    int ret = uart_irq_callback_user_data_set(uart, uart_isr, NULL);

    if (ret < 0) {
        printk("CASE UART: interrupt setup failed (%d)\n", ret);
        return ret;
    }

    atomic_set(&rx_enabled, 0);
    return 0;
}

void case_uart_rx_enable(bool enable)
{
    if (enable) {
        uart_irq_rx_disable(uart);
        rx_idx = 0;                         /* drop any partial frame */
        atomic_set(&rx_enabled, 1);
        uart_irq_rx_enable(uart);
    } else {
        atomic_set(&rx_enabled, 0);
        uart_irq_rx_disable(uart);
    }
}

static ui_batt_t map_battery(uint8_t level)
{
    switch (level) {
    case BATT_LEVEL_0:   return UI_BATT_BELOW_25;
    case BATT_LEVEL_25:  return UI_BATT_25;
    case BATT_LEVEL_50:  return UI_BATT_50;
    case BATT_LEVEL_75:  return UI_BATT_75;
    case BATT_LEVEL_100: return UI_BATT_100;
    default:             return UI_BATT_UNKNOWN;
    }
}

static ui_ble_t map_ble(uint8_t state)
{
    switch (state) {
    case BLE_OFF:               return UI_BLE_OFF;
    case BLE_ADVERTISING:       return UI_BLE_ADVERTISING;
    case BLE_CONNECTED:         return UI_BLE_CONNECTED;
    case BLE_TRANSFERRING:      return UI_BLE_TRANSFERRING;
    case BLE_TRANSFER_COMPLETE: return UI_BLE_TRANSFER_COMPLETE;
    default:                    return UI_BLE_UNKNOWN;
    }
}

int wearable_frame_parse(const uint8_t *frame, size_t len, struct wearable_status *out)
{
    if (len != CASE_LINK_FRAME_LEN || frame[0] != CASE_LINK_SYNC) {
        return -EINVAL;
    }
    if (frame[1] != CASE_LINK_VERSION) {
        return -ENOTSUP;                    /* retainer firmware mismatch */
    }

    uint8_t check = (uint8_t)crc16_ccitt(0xFF, &frame[1], 5);

    if (check != frame[6]) {
        return -EBADMSG;
    }

    uint8_t charge = frame[3];
    uint8_t errors = frame[5];

    out->battery     = map_battery(frame[2]);
    out->ble         = map_ble(frame[4]);
    out->charging    = (charge == CHG_CHARGING);
    out->charge_full = (charge == CHG_FULL);
    out->error_mask  = errors;

    out->error = (charge == CHG_ERROR) || (errors & ERR_PMIC);

    return 0;
}