#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include "states.h"
#include "uart.h"

static atomic_t current_state = ATOMIC_INIT(STATE_IDLE);
static atomic_t previous_state = ATOMIC_INIT(STATE_IDLE);
static atomic_t error_code = ATOMIC_INIT(ERROR_NONE);

const char *sm_state_name(system_state_t state)
{
    switch (state) {
    case STATE_IDLE:    return "IDLE";
    case STATE_CONNECT: return "CONNECT";
    case STATE_CHARGE:  return "CHARGE";
    case STATE_CLEAN:   return "CLEAN";
    case STATE_DONE:    return "DONE";
    case STATE_ERROR:   return "ERROR";
    default:            return "UNKNOWN";
    }
}

static void idle_entry(void)
{
    uv_set(false);
    charge_power_set(false);
    ui_set(UI_IDLE);
    ui_set_battery(UI_BATT_UNKNOWN);
    ui_set_ble(UI_BLE_UNKNOWN);
}

static void connect_entry(void)
{
    charge_power_set(true);
    case_uart_rx_enable(true);
    ui_set(UI_CHARGING);
}

static void charge_entry(void)
{
    ui_set(UI_CHARGING);
}

static void clean_entry(void)
{
    ui_set(UI_FULL_CLEANING);
}

static void done_entry(void)
{
    uv_set(false);
    ui_set(UI_READY);
}

static void error_entry(void)
{
    uv_set(false);
    charge_power_set(false);
    ui_set(UI_ERROR);

    printk("ERROR: code %d (from %s)\n", (int)atomic_get(&error_code),
           sm_state_name((system_state_t)atomic_get(&previous_state)));
}

static void run_entry(system_state_t state)
{
    switch (state) {
    case STATE_IDLE:    idle_entry();    break;
    case STATE_CONNECT: connect_entry(); break;
    case STATE_CHARGE:  charge_entry();  break;
    case STATE_CLEAN:   clean_entry();   break;
    case STATE_DONE:    done_entry();    break;
    case STATE_ERROR:   error_entry();   break;
    default:                             break;
    }
}

system_state_t sm_get_state(void)
{
    return (system_state_t)atomic_get(&current_state);
}

error_code_t sm_get_error(void)
{
    return (error_code_t)atomic_get(&error_code);
}

void sm_transition(system_state_t next)
{
    system_state_t cur = sm_get_state();

    if (next == cur) {
        return;
    }

    printk("State: %s -> %s\n", sm_state_name(cur), sm_state_name(next));

    atomic_set(&previous_state, cur);
    atomic_set(&current_state, next);

    if (next != STATE_ERROR) {
        atomic_set(&error_code, ERROR_NONE);
    }

    run_entry(next);
}

void sm_raise_error(error_code_t code)
{
    atomic_set(&error_code, code);

    if (sm_get_state() == STATE_ERROR) {
        error_entry();
        return;
    }
    sm_transition(STATE_ERROR);
}

void sm_init(error_code_t boot_error)
{
    atomic_set(&previous_state, STATE_IDLE);

    if (boot_error != ERROR_NONE) {
        atomic_set(&current_state, STATE_ERROR);
        atomic_set(&error_code, boot_error);
        printk("Error in intialzation \n");
        error_entry();
    } else {
        atomic_set(&current_state, STATE_IDLE);
        atomic_set(&error_code, ERROR_NONE);
        printk("State machine initialized in IDLE\n");
        idle_entry();
    }
}