#ifndef STATES_H
#define STATES_H

#include <zephyr/kernel.h>
#include <stdbool.h>

typedef enum {
    STATE_IDLE = 0,     /* no device; UV off, power off */
    STATE_CONNECT,      /* device detected; power on, waiting for charge current */
    STATE_CHARGE,       /* charging; watching current */
    STATE_CLEAN,        /* charged; UV on once lid is closed */
    STATE_DONE,         /* charged + cleaned; "ready" */
    STATE_ERROR,        /* UV and power off; error shown */
} system_state_t;

/* Add new events at the end so existing numbers don't change. */
typedef enum {
    EVT_NONE = 0,

    /* Lid micro switch*/
    EVT_LID_OPENED,
    EVT_LID_CLOSED,

    /* Wearable presence sensor */
    EVT_DEVICE_DETECTED,
    EVT_DEVICE_REMOVED,

    /* Timers */
    EVT_CLEAN_DONE,
    EVT_ERROR_TIMEOUT,

    EVT_WEARABLE_FULL,
    EVT_WEARABLE_ERROR,
    EVT_WEARABLE_CHARGING,
    EVT_CHARGE_NOT_STARTED,     /* connect timer expired with no charging report */
} system_event_t;

typedef enum {
    ERROR_NONE = 0,
    ERROR_LID_OPEN_DURING_UV,
    ERROR_OVERCHARGE,
    ERROR_CHARGE_NOT_STARTED,
    ERROR_DEVICE_REMOVED_EARLY,     /* removed during CONNECT or CHARGE */
} error_code_t;

/* UI indicator states */
typedef enum {
    UI_IDLE = 0,
    UI_CHARGING,
    UI_FULL_CLEANING,
    UI_READY,
    UI_ERROR,
} ui_case_t;

typedef enum {
    UI_BATT_UNKNOWN = 0,
    UI_BATT_BELOW_25,
    UI_BATT_25,
    UI_BATT_50,
    UI_BATT_75,
    UI_BATT_100,
} ui_batt_t;

typedef enum {
    UI_BLE_UNKNOWN = 0,
    UI_BLE_OFF,
    UI_BLE_ADVERTISING,
    UI_BLE_CONNECTED,
    UI_BLE_TRANSFERRING,
    UI_BLE_TRANSFER_COMPLETE,
} ui_ble_t;

struct wearable_status {
    ui_batt_t battery;
    ui_ble_t  ble;
    bool      charging;
    bool      charge_full;
    bool      error;
    uint8_t   error_mask;
};

void sm_init(error_code_t boot_error);
system_state_t sm_get_state(void);
error_code_t sm_get_error(void);
const char *sm_state_name(system_state_t state);
void sm_transition(system_state_t next);
void sm_raise_error(error_code_t code);

void post_event(system_event_t evt);
void wearable_frame_received(const uint8_t *data, size_t len);

bool lid_is_closed(void);
bool device_is_present(void);
void uv_set(bool on);
void charge_power_set(bool on);
void ui_set(ui_case_t status);
void ui_set_battery(ui_batt_t level);
void ui_set_ble(ui_ble_t ble);

int wearable_frame_parse(const uint8_t *frame, size_t len, struct wearable_status *out);

#endif