#include <zephyr/kernel.h>
#include <string.h>
#include <zephyr/sys/atomic.h>
#include "states/states.h"
#include "uart/uart.h"
#include "led_fx/led_fx.h"

#define STATE_STACK_SIZE    2048
#define STATE_PRIORITY      3
#define UART_STACK_SIZE     1536
#define UART_PRIORITY       4
#define LED_STACK_SIZE      1024
#define LED_PRIORITY        6       /* lowest: animation only, never blocks the state machine */

#define LED_COLOR_CHARGING  LED_HEX(0xFF7800)   /* orange */
#define LED_COLOR_CLEANING  LED_HEX(0x6000FF)   /* UV violet */
#define LED_COLOR_READY     LED_HEX(0x00FF00)   /* green */
#define LED_COLOR_ERROR     LED_HEX(0xFF0000)   /* red */
#define LED_OFF             LED_HEX(0)
#define ERROR_BLINK_MS      500

#define WEARABLE_FRAME_MAX  16

#define LID_DEBOUNCE_MS         50
#define CONNECT_TIMEOUT_S       60
#define UV_CLEAN_TIME_S         120
#define ERROR_TIMEOUT_MIN       10  

/* Event Queue */
K_MSGQ_DEFINE(event_queue, sizeof(system_event_t), 16, 4);

void post_event(system_event_t evt)
{
    if (k_msgq_put(&event_queue, &evt, K_NO_WAIT) != 0) {
        printk("EVT: queue full, dropped event %d\n", evt);
    }
}

static void uv_timer_expiry(struct k_timer *t)      { post_event(EVT_CLEAN_DONE); }
static void connect_timer_expiry(struct k_timer *t) { post_event(EVT_CHARGE_NOT_STARTED); }

K_TIMER_DEFINE(uv_timer, uv_timer_expiry, NULL);
K_TIMER_DEFINE(connect_timer, connect_timer_expiry, NULL);

/* Lid switch */
static void lid_debounce_handler(struct k_work *work)
{
    post_event(lid_is_closed() ? EVT_LID_CLOSED : EVT_LID_OPENED);
}
K_WORK_DELAYABLE_DEFINE(lid_debounce_work, lid_debounce_handler);

void lid_isr(void)
{
    if (!lid_is_closed()) {
        uv_set(false);
    }
    k_work_reschedule(&lid_debounce_work, K_MSEC(LID_DEBOUNCE_MS));
}

void presence_isr(void)
{
    post_event(device_is_present() ? EVT_DEVICE_DETECTED : EVT_DEVICE_REMOVED);
}

/* LEDs
 * ui_set*() only record what to show (called from the state/UART threads);
 * led_thread draws it, since battery_charging() and bounce() block for seconds. */
static atomic_t ui_case = ATOMIC_INIT(UI_IDLE);
static atomic_t ui_batt = ATOMIC_INIT(UI_BATT_UNKNOWN);
static K_SEM_DEFINE(ui_changed, 0, 1);

void ui_set(ui_case_t status)
{
    atomic_set(&ui_case, status);
    k_sem_give(&ui_changed);
}

void ui_set_battery(ui_batt_t level)
{
    if (atomic_set(&ui_batt, level) != level) {
        k_sem_give(&ui_changed);
    }
}

void ui_set_ble(ui_ble_t ble)
{
    ARG_UNUSED(ble);    /* no LED for BLE yet */
}

/* ui_batt_t → percent for battery_show()/battery_charging() (0 % = no LEDs lit) */
static int ui_batt_pct(ui_batt_t level)
{
    switch (level) {
    case UI_BATT_BELOW_25: return 10;   /* 1 LED */
    case UI_BATT_25:       return 25;   /* 1 LED */
    case UI_BATT_50:       return 50;   /* 2 LEDs */
    case UI_BATT_75:       return 75;   /* 3 LEDs */
    case UI_BATT_100:      return 100;  /* 4 LEDs */
    default:               return 0;    /* unknown: whole bar animates */
    }
}

void led_thread(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1); ARG_UNUSED(p2); ARG_UNUSED(p3);

    if (led_fx_init() != 0) {
        printk("LED: strip not ready\n");
        return;
    }
    printk("LED thread started\n");

    bool blink_on = false;

    while (1) {
        int pct = ui_batt_pct((ui_batt_t)atomic_get(&ui_batt));

        switch ((ui_case_t)atomic_get(&ui_case)) {
        case UI_CHARGING:       /* one ~3 s fill cycle, then re-check state */
            battery_charging(pct, LED_COLOR_CHARGING);
            break;

        case UI_FULL_CLEANING:  /* one ~2 s violet sweep while UV cleans */
            bounce(.color = LED_COLOR_CLEANING);
            break;

        case UI_READY:          /* charged + cleaned: full green bar */
            battery_show(100, LED_COLOR_READY);
            k_sem_take(&ui_changed, K_FOREVER);
            break;

        case UI_ERROR:          /* whole bar blinks red */
            blink_on = !blink_on;
            battery_show(blink_on ? 100 : 0, LED_COLOR_ERROR);
            k_sem_take(&ui_changed, K_MSEC(ERROR_BLINK_MS));
            break;

        case UI_IDLE:
        default:
            battery_show(0, LED_OFF);
            k_sem_take(&ui_changed, K_FOREVER);
            break;
        }
    }
}

/* UART */
struct wearable_frame {
    uint8_t len;
    uint8_t data[WEARABLE_FRAME_MAX];
};
K_MSGQ_DEFINE(frame_q, sizeof(struct wearable_frame), 4, 4);

void wearable_frame_received(const uint8_t *data, size_t len)
{
    struct wearable_frame f;

    if (len == 0 || len > WEARABLE_FRAME_MAX) {
        return;
    }
    f.len = (uint8_t)len;
    memcpy(f.data, data, len);
    k_msgq_put(&frame_q, &f, K_NO_WAIT);
}

void uart_thread(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1); ARG_UNUSED(p2); ARG_UNUSED(p3);
    printk("UART thread started\n");

    struct wearable_frame f;
    struct wearable_status st;
    bool was_charging = false, was_full = false, was_error = false;

    while (1) {
        k_msgq_get(&frame_q, &f, K_FOREVER);

        if (wearable_frame_parse(f.data, f.len, &st) != 0) {
            continue;
        }

        if (sm_get_state() == STATE_IDLE) {
            was_charging = was_full = was_error = false;
            continue;
        }

        ui_set_battery(st.battery);
        ui_set_ble(st.ble);

        if (st.charging && !was_charging) {
            post_event(EVT_WEARABLE_CHARGING);
        }
        if (st.charge_full && !was_full) {
            post_event(EVT_WEARABLE_FULL);
        }
        if (st.error && !was_error) {
            post_event(EVT_WEARABLE_ERROR);
        }
        was_charging = st.charging;
        was_full = st.charge_full;
        was_error = st.error;
    }
}

/* State thread */
void state_thread(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1); ARG_UNUSED(p2); ARG_UNUSED(p3);
    printk("State thread started\n");

    system_event_t evt;
    bool uv_running = false;

    bool reinsert = false;

    while (1) {
        switch (sm_get_state()) {

        /* ── IDLE: wait for a device ── */
        case STATE_IDLE:
            if (!reinsert && device_is_present()) {
                sm_transition(STATE_CONNECT);
                break;
            }
            k_msgq_get(&event_queue, &evt, K_FOREVER);
            if (evt == EVT_DEVICE_REMOVED) {
                reinsert = false;
            } else if (evt == EVT_DEVICE_DETECTED && !reinsert) {
                sm_transition(STATE_CONNECT);
            }
            break;

        /* ── CONNECT: power on, wait for the wearable to report charging ── */
        case STATE_CONNECT:
            if (k_timer_remaining_get(&connect_timer) == 0) {
                k_timer_start(&connect_timer, K_SECONDS(CONNECT_TIMEOUT_S), K_NO_WAIT);
            }
            k_msgq_get(&event_queue, &evt, K_FOREVER);
            switch (evt) {
            case EVT_WEARABLE_CHARGING:
                k_timer_stop(&connect_timer);
                sm_transition(STATE_CHARGE);
                break;
            case EVT_WEARABLE_FULL:
                k_timer_stop(&connect_timer);
                sm_transition(STATE_CLEAN);
                break;
            case EVT_DEVICE_REMOVED:
                k_timer_stop(&connect_timer);
                sm_raise_error(ERROR_DEVICE_REMOVED_EARLY);
                break;
            case EVT_CHARGE_NOT_STARTED:
                sm_raise_error(ERROR_CHARGE_NOT_STARTED);
                break;
            case EVT_WEARABLE_ERROR:
                k_timer_stop(&connect_timer);
                sm_raise_error(ERROR_OVERCHARGE);
                break;
            default:
                break;
            }
            break;

        /* ── CHARGE: wait for full or a fault ── */
        case STATE_CHARGE:
            k_msgq_get(&event_queue, &evt, K_FOREVER);
            switch (evt) {
            case EVT_WEARABLE_FULL:
                sm_transition(STATE_CLEAN);
                break;
            case EVT_WEARABLE_ERROR:
                sm_raise_error(ERROR_OVERCHARGE);
                break;
            case EVT_DEVICE_REMOVED:
                sm_raise_error(ERROR_DEVICE_REMOVED_EARLY);
                break;
            default:
                break;
            }
            break;

        /* ── CLEAN: UV runs only with the lid closed ── */
        case STATE_CLEAN:
            if (!uv_running && lid_is_closed() && device_is_present()) {
                uv_set(true);
                uv_running = true;
                k_timer_start(&uv_timer, K_SECONDS(UV_CLEAN_TIME_S), K_NO_WAIT);
            }
            k_msgq_get(&event_queue, &evt, K_FOREVER);
            switch (evt) {
            case EVT_LID_OPENED:
                if (uv_running) {
                    k_timer_stop(&uv_timer);
                    uv_running = false;
                    sm_raise_error(ERROR_LID_OPEN_DURING_UV);
                }
                break;
            case EVT_CLEAN_DONE:
                uv_set(false);
                uv_running = false;
                sm_transition(STATE_DONE);
                break;
            case EVT_DEVICE_REMOVED:
                if (!uv_running) {
                    sm_transition(STATE_IDLE);
                }
                break;
            case EVT_WEARABLE_ERROR:
                k_timer_stop(&uv_timer);
                uv_set(false);
                uv_running = false;
                sm_raise_error(ERROR_OVERCHARGE);
                break;
            default:
                break;
            }
            break;

        /* ── DONE: ready until the device is taken out ── */
        case STATE_DONE:
            k_msgq_get(&event_queue, &evt, K_FOREVER);
            if (evt == EVT_DEVICE_REMOVED) {
                sm_transition(STATE_IDLE);
            }
            break;

        /* ── ERROR: UV and power already off, indicator red ── */
        case STATE_ERROR: {
            int64_t until = k_uptime_get() + (int64_t)ERROR_TIMEOUT_MIN * 60 * MSEC_PER_SEC;
            int64_t left;
            bool leave = false;

            while (!leave && (left = until - k_uptime_get()) > 0) {
                if (k_msgq_get(&event_queue, &evt, K_MSEC(left)) != 0) {
                    break;                      /* timed out */
                }
                if (evt == EVT_DEVICE_REMOVED || evt == EVT_DEVICE_DETECTED) {
                    leave = true;
                }
            }

            if (!leave && device_is_present()) {
                reinsert = true;
            }
            sm_transition(STATE_IDLE);
            break;
        }

        default:
            printk("Unknown state: %d\n", sm_get_state());
            k_msleep(1000);
            break;
        }
    }
}

K_THREAD_STACK_DEFINE(state_stack, STATE_STACK_SIZE);
K_THREAD_STACK_DEFINE(uart_stack, UART_STACK_SIZE);
K_THREAD_STACK_DEFINE(led_stack, LED_STACK_SIZE);
static struct k_thread state_thread_data;
static struct k_thread uart_thread_data;
static struct k_thread led_thread_data;

int main(void)
{
    printk("--------- BOOTING CHARGING CASE ---------\n");

    error_code_t boot_error = ERROR_NONE;
    uv_set(false);

    if (case_uart_init() < 0) {
        printk("UART: init failed, retainer status unavailable\n");
    }

    sm_init(boot_error);

    k_tid_t state_tid = k_thread_create(
        &state_thread_data, state_stack, K_THREAD_STACK_SIZEOF(state_stack),
        state_thread, NULL, NULL, NULL, STATE_PRIORITY, 0, K_NO_WAIT);
    k_thread_name_set(state_tid, "state");

    k_tid_t uart_tid = k_thread_create(
        &uart_thread_data, uart_stack, K_THREAD_STACK_SIZEOF(uart_stack),
        uart_thread, NULL, NULL, NULL, UART_PRIORITY, 0, K_NO_WAIT);
    k_thread_name_set(uart_tid, "uart");

    k_tid_t led_tid = k_thread_create(
        &led_thread_data, led_stack, K_THREAD_STACK_SIZEOF(led_stack),
        led_thread, NULL, NULL, NULL, LED_PRIORITY, 0, K_NO_WAIT);
    k_thread_name_set(led_tid, "led");

    return 0;
}