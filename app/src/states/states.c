/*
 * Case state machine: Zephyr SMF, flat (no parent states), one event per run.
 *
 * Safety: UV off happens in CLEAN exit, ERROR/IDLE entry, and directly in the
 * lid ISR (lid_sense.c) so it never waits on this queue. Charging (chg_pins) is on from
 * DOCKED until the retainer is removed: DOCKED/SYNC/CHARGE/CLEAN/DONE entry turns it on,
 * IDLE entry turns it off, and ERROR keeps it on except for the case's own power faults
 * (err_keeps_output). Every state with it on runs the source + current guards on
 * EVT_POLL, ERROR included.
 *
 * Flow: IDLE -frame-> DOCKED -ble init..transferring-> SYNC -upload done/failed/5 min->
 * CHARGE -full-> CLEAN (SKIP_CLEAN) -> DONE. DOCKED with ble off for 30 s -> CHARGE.
 *
 * Presence: there is no presence pin. The retainer is "there" while valid UART frames
 * arrive (USART1 RX is always on). IDLE pulses VIN for PROBE_ON_MS every PROBE_PERIOD_MS
 * so a retainer that only talks on power reports in; any frame in IDLE -> DOCKED. No
 * frame for PULLOUT_S: DOCKED/SYNC -> ERROR, CHARGE -> IDLE; DONE_PULLOUT_S: CLEAN/DONE
 * -> IDLE. IDLE_VIN_ON (states.h) holds VIN on in IDLE instead of pulsing it.
 *
 * Two timers, each tagged with a generation so an expiry already queued from
 * an earlier state is ignored:
 *   state_timer: IDLE VIN pulse end, DOCKED ble wait, SYNC timeout, CLEAN UV time,
 *                ERROR hold
 *   link_timer:  every state with the output on, restarted on every valid frame;
 *                IDLE: PROBE_PERIOD_MS between VIN probes
 * plus poll_timer (periodic, every state, never stopped): each EVT_POLL makes the main
 * thread read the USB-C source rating and, while charging is on, the charge current
 * (sm.usbc_ma / sm.imon_ua) before the state's run handler sees the event. ADC1 is
 * shared by chg_pins and usbc_sense, so it is only touched here, never from an ISR.
 */
#include <zephyr/kernel.h>
#include <zephyr/smf.h>
#include "states.h"
#include "events.h"
#include "hw.h"
#include "lid_sense.h"
#include "uart.h"
#include "led_fx.h"
#include "chg_pins.h"
#include "usbc_sense.h"

/* ---- Tunables: timing, poll interval, current thresholds ---------------------------- */

#define DOCK_BLE_WAIT_S     30      /* DOCKED: ble stays off this long -> CHARGE */
#define RECENT_FRAME_MS     10000   /* DOCKED: ...only if a frame came this recently */
#define SYNC_TIMEOUT_S      300     /* SYNC: upload not done -> CHARGE anyway */
#define PULLOUT_S           30      /* DOCKED/SYNC (-> ERROR), CHARGE (-> IDLE): no frame */
#define DONE_PULLOUT_S      15      /* CLEAN/DONE/lid ERROR: no frame -> removed -> IDLE */
#define UV_CLEAN_TIME_S     120
#define ERROR_HOLD_S        15      /* ERROR -> IDLE; not for the lid error (see error_run) */

/* IDLE presence probe: VIN (5 V on J5) on for PROBE_ON_MS every PROBE_PERIOD_MS. The
 * retainer must send a frame soon after VIN appears; RX is read the whole time, so a
 * frame after the pulse still counts. PROBE_MISS silent probes in a row = absent (only
 * used to clear the block after an error). */
#define PROBE_PERIOD_MS     5000
#define PROBE_ON_MS         1000
#define PROBE_MISS          2

/* Charge current (chg_imon_ua) guards, every state with VBUS on. UART frames are the
 * only source for charging/full/error/presence; current only guards overcurrent. */
#define POLL_MS             1000    /* EVT_POLL period: USB-C rating + charge current */
#define POLL_LOG            1       /* 1: printk each poll reading (bench); 0: quiet */
#define IMON_CONFIRM        3       /* consecutive polls: IMON read errors */
#define OVER_CONFIRM        2       /* consecutive polls above the overcurrent limit */
#define I_CHG_MAX_UA        20000   /* wearable's max charge current */
#define OVER_MARGIN_PCT     50      /* J5 also carries the wearable's system load + IMON error */
#define I_OVER_UA           (I_CHG_MAX_UA * (100 + OVER_MARGIN_PCT) / 100)  /* 30 mA */
#define SRC_BUDGET_PCT      80      /* overcurrent limit also capped at this % of the USB-C
				     * rating, only when usbc_ma > 0 (board draws the rest) */

/* USB-C source guard. The case has no battery, so a pulled cable just powers it down;
 * usbc_max_ma() <= 0 with power still present means a CC-less/bad cable or a bad source.
 * IDLE never probes without a source; states with VBUS on fail after SRC_CONFIRM polls
 * in a row of 0 or -EIO. */
#define SRC_CONFIRM         3

/* DEBUG: 1 = trace DOCKED/SYNC (each event, frame fields, why it left) as
 * "[uptime ms] SM ...". 0 = quiet. */
#define SYNC_DEBUG          1

#define STRACE(fmt, ...) do { \
	if (SYNC_DEBUG) { \
		printk("[%u] SM " fmt "\n", k_uptime_get_32(), ##__VA_ARGS__); \
	} \
} while (0)

/* ---- Event queue ------------------------------------------------------------------- */

K_MSGQ_DEFINE(event_q, sizeof(struct event), 16, 1);    /* all-uint8_t struct: byte aligned */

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

/* ISR context: only posts. The ADC reads happen in poll_read() on the main thread. */
static void poll_timer_fn(struct k_timer *t)
{
	event_post(EVT_POLL, 0);
}
static K_TIMER_DEFINE(poll_timer, poll_timer_fn, NULL);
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
	state_gen++;               /* anything already queued is now stale */
	link_gen++;
}

/* ---- State machine context --------------------------------------------------------- */

static const struct smf_state states[STATE_COUNT];

static const char *const names[STATE_COUNT] = {
	"IDLE", "DOCKED", "SYNC", "CHARGE", "CLEAN", "DONE", "ERROR",
};

static struct {
	struct smf_ctx ctx;                 /* must be first */
	struct event evt;                   /* event being handled */
	enum case_state cur;
	enum case_state next;               /* set by go() before exit runs, for exit actions */
	enum case_error err;
	uint8_t batt;                       /* last enum batt_level from a frame */
	bool uv_on;
	uint8_t n_over, n_err, n_src;       /* VBUS on: consecutive polls in each band */
	uint32_t last_frame_ms;             /* k_uptime_get_32() of the last valid frame */
	bool heard;                         /* IDLE: a frame arrived since the last probe */
	uint8_t n_miss;                     /* IDLE: silent probes in a row */
	bool block_reconnect;               /* after an ERROR hold: wait until the retainer is gone */
	int usbc_ma;                        /* last EVT_POLL: usbc_max_ma() (0/500/1500/3000, <0 err) */
	int32_t imon_ua;                    /* last EVT_POLL: charge current, 0 while off, <0 err */
} sm;

/* SKIP_CLEAN and SKIP_IDLE_GATE are in states.h (main.c uses SKIP_CLEAN too). */

static void go(enum case_state next)
{
	if (SKIP_CLEAN && next == STATE_CLEAN) {
		printk("State: CLEAN skipped (UV disabled)\n");
		next = STATE_DONE;
	}
	printk("State: %s -> %s\n", names[sm.cur], names[next]);
	sm.next = next;
	smf_set_state(SMF_CTX(&sm), &states[next]);
}

static void fail(enum case_error err)
{
	sm.err = err;
	go(STATE_ERROR);
}

/* ERROR keeps the charge output on except for the case's own power faults (overcurrent,
 * IMON, no source): cutting it looks like an undock to the retainer. */
static bool err_keeps_output(enum case_error err)
{
	return err == CASE_ERR_LID_OPEN_DURING_UV || err == CASE_ERR_LINK_TIMEOUT ||
	       err == CASE_ERR_WEARABLE;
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

static void imon_start(void)
{
	sm.n_over = sm.n_err = sm.n_src = 0;
	sm.last_frame_ms = k_uptime_get_32();   /* entering counts as "just heard from it" */
}

/* EVT_POLL, main thread, before the state's run handler. IMON is only read while
 * charging is on: off, it reads 1–2 counts whatever the load, and the 1000-sample
 * average blocks this thread for tens of ms. */
static void poll_read(void)
{
	int prev_ma = sm.usbc_ma;

	sm.usbc_ma = usbc_max_ma();
	if (chg_is_on()) {
		int32_t raw100 = chg_imon_raw100();

		sm.imon_ua = raw100 < 0 ? raw100 : chg_imon_ua(raw100);
	} else {
		sm.imon_ua = 0;
	}
	if (POLL_LOG && (chg_is_on() || sm.usbc_ma != prev_ma)) {
		printk("POLL: usbc %d mA, chg %s, imon %d uA\n", sm.usbc_ma,
		       chg_is_on() ? "on" : "off", (int)sm.imon_ua);
	}
}

/* Count consecutive polls in a band; true once it reaches `need`. */
static bool confirm(uint8_t *n, bool in_band, uint8_t need)
{
	*n = in_band ? MIN(*n + 1, need) : 0;
	return *n >= need;
}

/* Overcurrent limit in µA: I_OVER_UA, capped at SRC_BUDGET_PCT of the advertised USB-C
 * rating only when that rating is known (> 0), so a missing/failed reading can't trip it. */
static int32_t over_limit_ua(void)
{
	int32_t lim = I_OVER_UA;

	if (sm.usbc_ma > 0) {
		lim = MIN(lim, sm.usbc_ma * (10 * SRC_BUDGET_PCT));   /* mA * 1000 * pct / 100 */
	}
	return lim;
}

/* VBUS on, on EVT_POLL: USB-C source guard. -EIO counts as no source.
 * Returns true if the state was failed. */
static bool src_guard(void)
{
	if (SKIP_IDLE_GATE) {
		return false;
	}
	if (confirm(&sm.n_src, sm.usbc_ma <= 0, SRC_CONFIRM)) {
		printk("USBC: no source (%d) for %d polls\n", sm.usbc_ma, SRC_CONFIRM);
		chg_set(false);                         /* now, not only in exit/ERROR entry */
		uv_set(false);
		fail(CASE_ERR_NO_SOURCE);
		return true;
	}
	return false;
}

/* VBUS on, on EVT_POLL: current checks every state with charge on shares. Returns true if
 * the reading is unusable or the state was failed, so the caller does nothing more. */
static bool imon_guard(void)
{
	int32_t ua = sm.imon_ua;

	if (confirm(&sm.n_err, ua < 0, IMON_CONFIRM)) {
		fail(CASE_ERR_IMON);                    /* backup checks blind: stop charging */
		return true;
	}
	if (ua < 0) {
		return true;
	}
	if (confirm(&sm.n_over, ua > over_limit_ua(), OVER_CONFIRM)) {
		printk("IMON: %d uA > limit %d uA\n", (int)ua, (int)over_limit_ua());
		chg_set(false);                         /* now, not only in exit/ERROR entry */
		fail(CASE_ERR_OVERCURRENT);
		return true;
	}
	return false;
}

/* ---- IDLE -------------------------------------------------------------------------- */

static void idle_entry(void *o)
{
	sm.cur = STATE_IDLE;
	uv_set(false);
	chg_set(false);
	led_set(LED_PAT_IDLE);
	sm.err = CASE_ERR_NONE;
	sm.heard = true;            /* no earlier probe to count as a miss */
	sm.n_miss = 0;
	timer_start(&link_timer, &link_gen, K_NO_WAIT);     /* first probe now */
}

/* IDLE, link_timer every PROBE_PERIOD_MS: score the last probe, then pulse VIN (needs a
 * USB-C source unless SKIP_IDLE_GATE). The pulse ends on the state_timer. IDLE_VIN_ON
 * and not blocked: VIN is turned on and left on instead (retried each tick if the
 * source gate kept it off). */
static void idle_probe(void)
{
	timer_start(&link_timer, &link_gen, K_MSEC(PROBE_PERIOD_MS));
	if (confirm(&sm.n_miss, !sm.heard, PROBE_MISS) && sm.block_reconnect) {
		printk("IDLE: gone, unblocked\n");
		sm.block_reconnect = false;
	}
	sm.heard = false;
	if (!SKIP_IDLE_GATE && usbc_max_ma() <= 0) {
		return;
	}
	if (IDLE_VIN_ON && !sm.block_reconnect) {
		if (!chg_is_on()) {
			printk("IDLE: VIN on (IDLE_VIN_ON)\n");
			chg_set(true);
			imon_start();
		}
		return;
	}
	if (POLL_LOG) {
		printk("IDLE: probe\n");
	}
	chg_set(true);
	timer_start(&state_timer, &state_gen, K_MSEC(PROBE_ON_MS));
}

static enum smf_state_result idle_run(void *o)
{
	switch (sm.evt.id) {
	case EVT_FRAME:             /* retainer is there */
		sm.heard = true;
		if (sm.block_reconnect) {
			printk("IDLE: blocked\n");
			break;
		}
		go(STATE_DOCKED);       /* VIN stays on if mid-pulse: DOCKED turns it on */
		event_post_full(&sm.evt);   /* DOCKED handles this same frame */
		break;
	case EVT_LINK_TIMEOUT:
		if (timeout_is(EVT_LINK_TIMEOUT, link_gen)) {
			idle_probe();
		}
		break;
	case EVT_POLL:              /* IDLE_VIN_ON: VIN held on, guard it like VBUS-on states */
		if (IDLE_VIN_ON && !sm.block_reconnect && chg_is_on()) {
			(void)(src_guard() || imon_guard());
		}
		break;
	case EVT_STATE_TIMEOUT:
		if (timeout_is(EVT_STATE_TIMEOUT, state_gen)) {
			chg_set(false);     /* end of the VIN pulse */
		}
		break;
	}
	return SMF_EVENT_HANDLED;
}

/* CLEAN/DONE/lid ERROR: frames keep the link timer going; none for DONE_PULLOUT_S
 * means the retainer was taken out. Returns true if it left the state. */
static bool removal_check(void)
{
	if (sm.evt.id == EVT_FRAME) {
		timer_start(&link_timer, &link_gen, K_SECONDS(DONE_PULLOUT_S));
	} else if (timeout_is(EVT_LINK_TIMEOUT, link_gen)) {
		printk("Retainer gone\n");
		go(STATE_IDLE);
		return true;
	}
	return false;
}

/* ---- DOCKED / SYNC / CHARGE --------------------------------------------------------
 * VBUS on from DOCKED through DONE: each entry turns it on (no blip, it already is), IDLE
 * and ERROR entry decide again. Every valid frame restarts the pull-out timer. */

/* EVT_FRAME in DOCKED/SYNC/CHARGE. Returns true if the frame failed the state. */
static bool docked_frame(void)
{
	timer_start(&link_timer, &link_gen, K_SECONDS(PULLOUT_S));
	sm.batt = sm.evt.batt;
	sm.last_frame_ms = k_uptime_get_32();
	STRACE("frame: chg %u batt %u ble %u err 0x%02x", sm.evt.chg, sm.evt.batt, sm.evt.ble,
	       sm.evt.err);
	if (sm.evt.chg == CHG_ERROR) {
		fail(CASE_ERR_WEARABLE);                /* VBUS stays on (err_keeps_output) */
		return true;
	}
	return false;
}

static bool pulled_out(void)
{
	if (timeout_is(EVT_LINK_TIMEOUT, link_gen)) {
		STRACE("no frame %ds: pulled out", PULLOUT_S);
		return true;
	}
	return false;
}

static void docked_entry(void *o)
{
	sm.cur = STATE_DOCKED;
	sm.batt = BATT_LEVEL_0;
	chg_set(true);
	imon_start();
	show_batt();
	timer_start(&state_timer, &state_gen, K_SECONDS(DOCK_BLE_WAIT_S));
	timer_start(&link_timer, &link_gen, K_SECONDS(PULLOUT_S));
}

static enum smf_state_result docked_run(void *o)
{
	/* evt: 1 LID_OPENED, 2 LID_CLOSED, 3 FRAME, 4 STATE_TIMEOUT, 5 LINK_TIMEOUT, 6 POLL */
	STRACE("docked: evt %u arg %u", sm.evt.id, sm.evt.arg);
	switch (sm.evt.id) {
	case EVT_FRAME:
		if (docked_frame()) {
			break;
		}
		if (sm.evt.ble == BLE_TRANSFER_COMPLETE) {
			go(STATE_CHARGE);                   /* upload already finished */
		} else if (sm.evt.ble >= BLE_INIT && sm.evt.ble <= BLE_TRANSFERRING) {
			go(STATE_SYNC);
		} else {
			show_batt();
		}
		break;
	case EVT_POLL:
		(void)(src_guard() || imon_guard());
		break;
	case EVT_STATE_TIMEOUT:     /* ble stayed off: charge, unless it was pulled out */
		if (timeout_is(EVT_STATE_TIMEOUT, state_gen)) {
			if ((uint32_t)(k_uptime_get_32() - sm.last_frame_ms) < RECENT_FRAME_MS) {
				STRACE("ble off %ds -> CHARGE", DOCK_BLE_WAIT_S);
				go(STATE_CHARGE);
			} else {
				STRACE("no recent frame: pulled out");
				fail(CASE_ERR_LINK_TIMEOUT);
			}
		}
		break;
	case EVT_LINK_TIMEOUT:
		if (pulled_out()) {
			fail(CASE_ERR_LINK_TIMEOUT);
		}
		break;
	}
	return SMF_EVENT_HANDLED;
}

/* SYNC LED per enum ble_state; unknown -> BLE_INIT's slow blink */
static const uint8_t sync_led[] = {
	[BLE_OFF]               = LED_PAT_BLE_INIT,
	[BLE_INIT]              = LED_PAT_BLE_INIT,
	[BLE_ADVERTISING]       = LED_PAT_BLE_ADVERTISING,
	[BLE_CONNECTED]         = LED_PAT_CONNECTED,
	[BLE_TRANSFERRING]      = LED_PAT_BLE_TRANSFERRING,
	[BLE_TRANSFER_COMPLETE] = LED_PAT_CONNECTED,
};

static void sync_show(uint8_t ble)
{
	led_set(ble < ARRAY_SIZE(sync_led) ? sync_led[ble] : LED_PAT_BLE_INIT);
}

static void sync_entry(void *o)
{
	sm.cur = STATE_SYNC;
	chg_set(true);
	imon_start();
	sync_show(sm.evt.ble);      /* entered from DOCKED on this frame */
	timer_start(&state_timer, &state_gen, K_SECONDS(SYNC_TIMEOUT_S));
	timer_start(&link_timer, &link_gen, K_SECONDS(PULLOUT_S));
}

static enum smf_state_result sync_run(void *o)
{
	STRACE("sync: evt %u arg %u", sm.evt.id, sm.evt.arg);
	switch (sm.evt.id) {
	case EVT_FRAME:
		if (docked_frame()) {
			break;
		}
		if (sm.evt.ble == BLE_TRANSFER_COMPLETE || (sm.evt.err & ERR_BLE)) {
			STRACE("upload %s -> CHARGE", (sm.evt.err & ERR_BLE) ? "failed" : "done");
			go(STATE_CHARGE);
		} else {
			sync_show(sm.evt.ble);
		}
		break;
	case EVT_POLL:
		(void)(src_guard() || imon_guard());
		break;
	case EVT_STATE_TIMEOUT:
		if (timeout_is(EVT_STATE_TIMEOUT, state_gen)) {
			STRACE("sync %ds -> CHARGE", SYNC_TIMEOUT_S);
			go(STATE_CHARGE);
		}
		break;
	case EVT_LINK_TIMEOUT:
		if (pulled_out()) {
			fail(CASE_ERR_LINK_TIMEOUT);
		}
		break;
	}
	return SMF_EVENT_HANDLED;
}

static void timers_exit(void *o)
{
	timers_stop();
}

static void charge_entry(void *o)
{
	sm.cur = STATE_CHARGE;
	chg_set(true);
	imon_start();
	show_batt();
	timer_start(&link_timer, &link_gen, K_SECONDS(PULLOUT_S));
}

/* "Full" comes only from a CHG_FULL frame: current alone is never full. */
static enum smf_state_result charge_run(void *o)
{
	switch (sm.evt.id) {
	case EVT_FRAME:
		if (docked_frame()) {
			break;
		}
		if (sm.evt.chg == CHG_FULL) {
			go(STATE_CLEAN);
		} else {
			show_batt();
		}
		break;
	case EVT_POLL:
		(void)(src_guard() || imon_guard());
		break;
	case EVT_LINK_TIMEOUT:
		if (pulled_out()) {
			go(STATE_IDLE);                     /* normal removal: no red */
		}
		break;
	}
	return SMF_EVENT_HANDLED;
}

/* ---- CLEAN ------------------------------------------------------------------------- */

static void uv_try_start(void)
{
	if (!sm.uv_on && lid_is_closed()) {
		uv_set(true);
		sm.uv_on = true;
		timer_start(&state_timer, &state_gen, K_SECONDS(UV_CLEAN_TIME_S));
	}
}

static void clean_entry(void *o)
{
	sm.cur = STATE_CLEAN;
	sm.uv_on = false;
	chg_set(true);              /* stays on through DONE */
	imon_start();
	timer_start(&link_timer, &link_gen, K_SECONDS(DONE_PULLOUT_S));
	led_set(LED_PAT_CLEANING);
	uv_try_start();             /* lid open: wait for EVT_LID_CLOSED */
}

static enum smf_state_result clean_run(void *o)
{
	if (removal_check()) {
		return SMF_EVENT_HANDLED;
	}
	switch (sm.evt.id) {
	case EVT_LID_CLOSED:
		uv_try_start();
		break;
	case EVT_POLL:
		(void)(src_guard() || imon_guard());
		break;
	case EVT_LID_OPENED:
		if (sm.uv_on) {         /* lid_sense already cut UV in the ISR */
			fail(CASE_ERR_LID_OPEN_DURING_UV);
		}
		break;
	case EVT_STATE_TIMEOUT:
		if (timeout_is(EVT_STATE_TIMEOUT, state_gen)) {
			go(STATE_DONE);
		}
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
	chg_set(true);              /* already on from CLEAN */
	imon_start();
	timer_start(&link_timer, &link_gen, K_SECONDS(DONE_PULLOUT_S));
	led_set(LED_PAT_READY);
}

static enum smf_state_result done_run(void *o)
{
	if (removal_check()) {
		return SMF_EVENT_HANDLED;
	}
	if (sm.evt.id == EVT_POLL) {
		(void)(src_guard() || imon_guard());
	} else if (sm.evt.id == EVT_FRAME && sm.evt.chg == CHG_ERROR) {
		fail(CASE_ERR_WEARABLE);
	}
	return SMF_EVENT_HANDLED;
}

/* ---- ERROR ------------------------------------------------------------------------- */

static void error_entry(void *o)
{
	if (sm.err == CASE_ERR_INIT) {
		printk("ERROR: code %d (init failed at boot)\n", sm.err);
	} else {
		printk("ERROR: code %d (from %s)\n", sm.err, names[sm.cur]);
	}
	sm.cur = STATE_ERROR;
	/* Kept for every error: uv_set(false) short-circuits before lid_is_closed() and
	 * (UV stub) touches no GPIO, so it is safe even if hw/lid init failed. */
	uv_set(false);
	/* Init failure: the charge GPIO may not be ready, so don't touch it. PB0 was already
	 * driven low at PRE_KERNEL_1 (chg_pins early-off). led_set() only sets a flag and
	 * wakes the LED thread, so it is safe either way: red shows the failure.
	 * The case's own power faults (overcurrent, IMON, no source) cut the output; the others
	 * keep it on, with the guards still running in error_run. */
	if (sm.err != CASE_ERR_INIT) {
		if (err_keeps_output(sm.err) && chg_is_on()) {
			imon_start();
			if (sm.err == CASE_ERR_LID_OPEN_DURING_UV) {    /* no hold: removal ends it */
				timer_start(&link_timer, &link_gen, K_SECONDS(DONE_PULLOUT_S));
			}
		} else {
			chg_set(false);
		}
	}
	led_set(LED_PAT_ERROR);
	/* No hold timer for init failure (stays until reset) or the lid error (clears on
	 * lid close only, see error_run). */
	if (sm.err != CASE_ERR_INIT && sm.err != CASE_ERR_LID_OPEN_DURING_UV) {
		timer_start(&state_timer, &state_gen, K_SECONDS(ERROR_HOLD_S));
	}
}

static enum smf_state_result error_run(void *o)
{
	if (sm.err == CASE_ERR_INIT) {
		return SMF_EVENT_HANDLED;
	}
	/* Output still on: the guards keep running; a trip re-enters ERROR with the new fault
	 * (OVERCURRENT/IMON/NO_SOURCE), whose entry cuts the output. */
	if (chg_is_on() && ((sm.err == CASE_ERR_LID_OPEN_DURING_UV && removal_check()) ||
			    (sm.evt.id == EVT_POLL && (src_guard() || imon_guard())))) {
		return SMF_EVENT_HANDLED;
	}
	if (sm.err == CASE_ERR_LID_OPEN_DURING_UV) {
		/* No timeout: a timeout would leave the device uncleaned. Lid closed -> CLEAN
		 * restarts a full UV cycle. */
		if (sm.evt.id == EVT_LID_CLOSED) {
			go(STATE_CLEAN);
		}
	} else if (timeout_is(EVT_STATE_TIMEOUT, state_gen)) {
		/* don't restart charging a retainer that just faulted until it's taken out
		 * (IDLE clears this after PROBE_MISS silent probes) */
		sm.block_reconnect = true;
		go(STATE_IDLE);
	}
	return SMF_EVENT_HANDLED;
}

/* ---- Table + loop ------------------------------------------------------------------ */

static const struct smf_state states[STATE_COUNT] = {
	[STATE_IDLE]    = SMF_CREATE_STATE(idle_entry,    idle_run,    timers_exit, NULL, NULL),
	[STATE_DOCKED]  = SMF_CREATE_STATE(docked_entry,  docked_run,  timers_exit, NULL, NULL),
	[STATE_SYNC]    = SMF_CREATE_STATE(sync_entry,    sync_run,    timers_exit, NULL, NULL),
	[STATE_CHARGE]  = SMF_CREATE_STATE(charge_entry,  charge_run,  timers_exit, NULL, NULL),
	[STATE_CLEAN]   = SMF_CREATE_STATE(clean_entry,   clean_run,   clean_exit,  NULL, NULL),
	[STATE_DONE]    = SMF_CREATE_STATE(done_entry,    done_run,    timers_exit, NULL, NULL),
	[STATE_ERROR]   = SMF_CREATE_STATE(error_entry,   error_run,   timers_exit, NULL, NULL),
};

void sm_run(bool init_ok)
{
	if (LISTEN_ONLY) {
		/* Charge output and UV were left off by init and are never turned on. Events
		 * are drained (else every frame logs "queue full") and dropped. */
		printk("LISTEN_ONLY: charging off, state machine off, logging retainer RX only\n");
		while (1) {
			k_msgq_get(&event_q, &sm.evt, K_FOREVER);
		}
	}
	if (CHG_HOLD && !CHG_PULSE) {
		printk("CHG_HOLD: state machine off, VIN held on, no guards, IMON every %d ms\n",
		       CHG_HOLD_IMON_MS);
		chg_set(true);
		while (1) {
			int64_t until = k_uptime_get() + CHG_HOLD_IMON_MS;
			int64_t left;
			int32_t raw100 = chg_imon_raw100();

			printk("[%u] IMON raw %d.%02d uA %d\n", k_uptime_get_32(),
			       raw100 / 100, raw100 % 100,
			       raw100 < 0 ? raw100 : chg_imon_ua(raw100));
			/* Drain events; K_NO_WAIT keeps the queue empty even at 0 ms. */
			while ((left = until - k_uptime_get()) > 0 ||
			       k_msgq_get(&event_q, &sm.evt, K_NO_WAIT) == 0) {
				if (left > 0) {
					(void)k_msgq_get(&event_q, &sm.evt, K_MSEC(left));
				}
			}
		}
	}
	if (CHG_PULSE) {
		printk("CHG_PULSE: state machine off, VIN %d ms on / %d ms off, no guards\n",
		       CHG_PULSE_ON_MS, CHG_PULSE_OFF_MS);
		for (bool on = true;; on = !on) {
			chg_set(on);
			printk("[%u] CHG_PULSE: VIN %s\n", k_uptime_get_32(), on ? "on" : "off");
			int64_t until = k_uptime_get() + (on ? CHG_PULSE_ON_MS : CHG_PULSE_OFF_MS);
			int64_t left;

			/* While on: print IMON every CHG_PULSE_IMON_MS (raw = 1/100 ADC counts,
			 * uA = 0 below the offset floor). Events are drained and dropped (else
			 * every frame logs "queue full"); RX frames are still logged by uart.c. */
			while ((left = until - k_uptime_get()) > 0) {
				if (on) {
					int32_t raw100 = chg_imon_raw100();

					printk("[%u] IMON raw %d.%02d uA %d\n", k_uptime_get_32(),
					       raw100 / 100, raw100 % 100,
					       raw100 < 0 ? raw100 : chg_imon_ua(raw100));
					left = until - k_uptime_get();
				}
				(void)k_msgq_get(&event_q, &sm.evt,
						 K_MSEC(on ? MIN(left, CHG_PULSE_IMON_MS) : left));
			}
		}
	}
	if (init_ok) {
		printk("State machine started in IDLE\n");
		sm.cur = STATE_IDLE;
		smf_set_initial(SMF_CTX(&sm), &states[STATE_IDLE]);
		k_timer_start(&poll_timer, K_MSEC(POLL_MS), K_MSEC(POLL_MS));
	} else {
		sm.err = CASE_ERR_INIT;     /* no poll: the ADC/charge drivers are not usable */
		sm.cur = STATE_ERROR;
		smf_set_initial(SMF_CTX(&sm), &states[STATE_ERROR]);
	}

	while (1) {
		k_msgq_get(&event_q, &sm.evt, K_FOREVER);
		if (sm.evt.id == EVT_POLL) {
			poll_read();
		}
		smf_run_state(SMF_CTX(&sm));
	}
}
