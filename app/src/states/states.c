/*
 * Case state machine: Zephyr SMF, flat (no parent states), one event per run.
 *
 * Safety: UV off happens in CLEAN exit, ERROR/IDLE entry, and directly in the
 * lid ISR (hw.c) so it never waits on this queue. Charging off happens in
 * ERROR/IDLE entry.
 *
 * Two timers, each tagged with a generation so an expiry already queued from
 * an earlier state is ignored:
 *   state_timer: CONNECT charge-not-started / blue hold, CLEAN UV time, ERROR hold
 *   link_timer:  CONNECT/CHARGE, restarted on every valid frame
 */
#include <zephyr/kernel.h>
#include <zephyr/smf.h>
#include "states.h"
#include "events.h"
#include "hw.h"
#include "uart.h"
#include "led_fx.h"

#define CONNECT_TIMEOUT_S   60      /* CONNECT: valid frames but no "charging" */
#define LINK_TIMEOUT_S      30      /* CONNECT/CHARGE: no valid frame at all */
#define BLUE_HOLD_MS        2000    /* CONNECT: blue stays at least this long */
#define UV_CLEAN_TIME_S     120
#define ERROR_HOLD_S        120     /* ERROR -> IDLE (lid error also clears on lid close) */

/* ---- Event queue ------------------------------------------------------------------- */

K_MSGQ_DEFINE(event_q, sizeof(struct event), 16, 4);

int event_post_full(const struct event *e)
{
	if (k_msgq_put(&event_q, e, K_NO_WAIT) != 0) {
		printk("EVT: queue full, dropped %d\n", e->id);
		return -ENOMSG;
	}
	return 0;
}

int event_post(uint8_t id, uint8_t arg)
{
	struct event e = { .id = id, .arg = arg };

	return event_post_full(&e);
}

/* ---- Timers ------------------------------------------------------------------------ */

static void state_timer_fn(struct k_timer *t)
{
	event_post(EVT_STATE_TIMEOUT, (uint8_t)(uintptr_t)k_timer_user_data_get(t));
}

static void link_timer_fn(struct k_timer *t)
{
	event_post(EVT_LINK_TIMEOUT, (uint8_t)(uintptr_t)k_timer_user_data_get(t));
}

static K_TIMER_DEFINE(state_timer, state_timer_fn, NULL);
static K_TIMER_DEFINE(link_timer, link_timer_fn, NULL);
static uint8_t state_gen, link_gen;

static void timer_start(struct k_timer *t, uint8_t *gen, k_timeout_t d)
{
	k_timer_stop(t);
	k_timer_user_data_set(t, (void *)(uintptr_t)++*gen);
	k_timer_start(t, d, K_NO_WAIT);
}

static void timers_stop(void)
{
	k_timer_stop(&state_timer);
	k_timer_stop(&link_timer);
	state_gen++;                /* anything already queued is now stale */
	link_gen++;
}

/* ---- State machine context --------------------------------------------------------- */

static const struct smf_state states[STATE_COUNT];

static const char *const names[STATE_COUNT] = {
	"IDLE", "CONNECT", "CHARGE", "CLEAN", "DONE", "ERROR",
};

static struct {
	struct smf_ctx ctx;                 /* must be first */
	struct event evt;                   /* event being handled */
	enum case_state cur;
	enum case_error err;
	uint8_t batt;                       /* last enum batt_level from a frame */
	bool linked;                        /* CONNECT: a valid frame has arrived */
	int64_t linked_at;
	const struct smf_state *pending;    /* CONNECT: next state, waiting out the blue hold */
	bool uv_on;
	bool block_reconnect;               /* after an ERROR timeout: wait for removal first */
} sm;

static void go(enum case_state next)
{
	printk("State: %s -> %s\n", names[sm.cur], names[next]);
	smf_set_state(SMF_CTX(&sm), &states[next]);
}

static void fail(enum case_error err)
{
	sm.err = err;
	go(STATE_ERROR);
}

/* Battery level -> CHARGE LED row */
static void show_batt(void)
{
	led_set(LED_PAT_CHARGE_0 + MIN(sm.batt, BATT_LEVEL_100));
}

static bool timeout_is(uint8_t id, uint8_t gen)
{
	return sm.evt.id == id && sm.evt.arg == gen;
}

/* ---- IDLE -------------------------------------------------------------------------- */

static void idle_entry(void *o)
{
	sm.cur = STATE_IDLE;
	uv_set(false);
	charge_power_set(false);
	led_set(LED_PAT_OFF);
	sm.err = CASE_ERR_NONE;
	if (device_is_present() && !sm.block_reconnect) {
		event_post(EVT_DEVICE_DETECTED, 0);     /* already in: go straight to CONNECT */
	}
}

static enum smf_state_result idle_run(void *o)
{
	if (sm.evt.id == EVT_DEVICE_REMOVED) {
		sm.block_reconnect = false;
	} else if (sm.evt.id == EVT_DEVICE_DETECTED && !sm.block_reconnect && device_is_present()) {
		go(STATE_CONNECT);
	}
	return SMF_EVENT_HANDLED;
}

/* ---- CONNECT ----------------------------------------------------------------------- */

static void connect_entry(void *o)
{
	sm.cur = STATE_CONNECT;
	sm.linked = false;
	sm.pending = NULL;
	sm.batt = BATT_LEVEL_0;
	led_set(LED_PAT_OFF);                       /* blue on the first valid frame */
	charge_power_set(true);
	timer_start(&state_timer, &state_gen, K_SECONDS(CONNECT_TIMEOUT_S));
	timer_start(&link_timer, &link_gen, K_SECONDS(LINK_TIMEOUT_S));
}

/* Leave CONNECT for `next`, but only once blue has been visible for BLUE_HOLD_MS. */
static void connect_advance(enum case_state next)
{
	int64_t left = BLUE_HOLD_MS - (k_uptime_get() - sm.linked_at);

	if (left <= 0) {
		go(next);
		return;
	}
	sm.pending = &states[next];
	timer_start(&state_timer, &state_gen, K_MSEC(left));
}

static enum smf_state_result connect_run(void *o)
{
	switch (sm.evt.id) {
	case EVT_FRAME:
		timer_start(&link_timer, &link_gen, K_SECONDS(LINK_TIMEOUT_S));
		sm.batt = sm.evt.batt;
		if (!sm.linked) {
			sm.linked = true;
			sm.linked_at = k_uptime_get();
			led_set(LED_PAT_CONNECTED);
		}
		if (sm.evt.chg == CHG_CHARGING) {
			connect_advance(STATE_CHARGE);
		} else if (sm.evt.chg == CHG_FULL) {
			connect_advance(STATE_CLEAN);     /* already full: skip CHARGE */
		} else if (sm.evt.chg == CHG_ERROR) {
			fail(CASE_ERR_WEARABLE);
		}
		break;
	case EVT_STATE_TIMEOUT:
		if (timeout_is(EVT_STATE_TIMEOUT, state_gen)) {
			if (sm.pending) {
				go(sm.pending - states);
			} else {
				fail(CASE_ERR_CHARGE_NOT_STARTED);
			}
		}
		break;
	case EVT_LINK_TIMEOUT:
		if (timeout_is(EVT_LINK_TIMEOUT, link_gen)) {
			fail(CASE_ERR_LINK_TIMEOUT);
		}
		break;
	case EVT_DEVICE_REMOVED:
		fail(CASE_ERR_REMOVED_EARLY);
		break;
	}
	return SMF_EVENT_HANDLED;
}

static void timers_exit(void *o)
{
	timers_stop();
}

/* ---- CHARGE ------------------------------------------------------------------------ */

static void charge_entry(void *o)
{
	sm.cur = STATE_CHARGE;
	show_batt();
	timer_start(&link_timer, &link_gen, K_SECONDS(LINK_TIMEOUT_S));
}

static enum smf_state_result charge_run(void *o)
{
	switch (sm.evt.id) {
	case EVT_FRAME:
		timer_start(&link_timer, &link_gen, K_SECONDS(LINK_TIMEOUT_S));
		sm.batt = sm.evt.batt;
		if (sm.evt.chg == CHG_FULL) {
			go(STATE_CLEAN);
		} else if (sm.evt.chg == CHG_ERROR) {
			fail(CASE_ERR_WEARABLE);
		} else {
			show_batt();
		}
		break;
	case EVT_LINK_TIMEOUT:
		if (timeout_is(EVT_LINK_TIMEOUT, link_gen)) {
			fail(CASE_ERR_LINK_TIMEOUT);
		}
		break;
	case EVT_DEVICE_REMOVED:
		fail(CASE_ERR_REMOVED_EARLY);
		break;
	}
	return SMF_EVENT_HANDLED;
}

/* ---- CLEAN ------------------------------------------------------------------------- */

static void uv_try_start(void)
{
	if (!sm.uv_on && lid_is_closed() && device_is_present()) {
		uv_set(true);
		sm.uv_on = true;
		timer_start(&state_timer, &state_gen, K_SECONDS(UV_CLEAN_TIME_S));
	}
}

static void clean_entry(void *o)
{
	sm.cur = STATE_CLEAN;
	sm.uv_on = false;
	charge_power_set(true);     /* keep topping up (also after a lid-error resume) */
	led_set(LED_PAT_CLEANING);
	uv_try_start();             /* lid open: wait for EVT_LID_CLOSED */
}

static enum smf_state_result clean_run(void *o)
{
	switch (sm.evt.id) {
	case EVT_LID_CLOSED:
		uv_try_start();
		break;
	case EVT_LID_OPENED:
		if (sm.uv_on) {         /* hw.c already cut UV in the ISR */
			fail(CASE_ERR_LID_OPEN_DURING_UV);
		}
		break;
	case EVT_STATE_TIMEOUT:
		if (timeout_is(EVT_STATE_TIMEOUT, state_gen)) {
			go(STATE_DONE);
		}
		break;
	case EVT_DEVICE_REMOVED:
		go(STATE_IDLE);
		break;
	case EVT_FRAME:
		if (sm.evt.chg == CHG_ERROR) {
			fail(CASE_ERR_WEARABLE);
		}
		break;
	}
	return SMF_EVENT_HANDLED;
}

static void clean_exit(void *o)
{
	uv_set(false);
	sm.uv_on = false;
	timers_stop();
}

/* ---- DONE -------------------------------------------------------------------------- */

static void done_entry(void *o)
{
	sm.cur = STATE_DONE;
	led_set(LED_PAT_READY);
}

static enum smf_state_result done_run(void *o)
{
	if (sm.evt.id == EVT_DEVICE_REMOVED) {
		go(STATE_IDLE);
	}
	return SMF_EVENT_HANDLED;
}

/* ---- ERROR ------------------------------------------------------------------------- */

static void error_entry(void *o)
{
	printk("ERROR: code %d (from %s)\n", sm.err, names[sm.cur]);
	sm.cur = STATE_ERROR;
	uv_set(false);
	charge_power_set(false);
	led_set(LED_PAT_ERROR);
	timer_start(&state_timer, &state_gen, K_SECONDS(ERROR_HOLD_S));
}

static enum smf_state_result error_run(void *o)
{
	if (sm.err == CASE_ERR_LID_OPEN_DURING_UV && sm.evt.id == EVT_LID_CLOSED) {
		/* fault cleared: resume cleaning, or nothing to clean if the device is gone */
		go(device_is_present() ? STATE_CLEAN : STATE_IDLE);
	} else if (timeout_is(EVT_STATE_TIMEOUT, state_gen)) {
		/* don't restart charging a device that just faulted until it's taken out */
		sm.block_reconnect = device_is_present();
		go(STATE_IDLE);
	}
	return SMF_EVENT_HANDLED;
}

/* ---- Table + loop ------------------------------------------------------------------ */

static const struct smf_state states[STATE_COUNT] = {
	[STATE_IDLE]    = SMF_CREATE_STATE(idle_entry,    idle_run,    NULL,        NULL, NULL),
	[STATE_CONNECT] = SMF_CREATE_STATE(connect_entry, connect_run, timers_exit, NULL, NULL),
	[STATE_CHARGE]  = SMF_CREATE_STATE(charge_entry,  charge_run,  timers_exit, NULL, NULL),
	[STATE_CLEAN]   = SMF_CREATE_STATE(clean_entry,   clean_run,   clean_exit,  NULL, NULL),
	[STATE_DONE]    = SMF_CREATE_STATE(done_entry,    done_run,    NULL,        NULL, NULL),
	[STATE_ERROR]   = SMF_CREATE_STATE(error_entry,   error_run,   timers_exit, NULL, NULL),
};

void sm_run(void)
{
	printk("State machine started in IDLE\n");
	smf_set_initial(SMF_CTX(&sm), &states[STATE_IDLE]);

	while (1) {
		k_msgq_get(&event_q, &sm.evt, K_FOREVER);
		smf_run_state(SMF_CTX(&sm));
	}
}
