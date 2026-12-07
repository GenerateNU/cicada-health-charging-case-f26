/*
 * Case state machine: Zephyr SMF, flat (no parent states), one event per run.
 *
 * Safety: UV off happens in CLEAN exit, ERROR/IDLE entry, and directly in the
 * lid ISR (lid_sense.c) so it never waits on this queue. Charging (chg_pins) is on from
 * CONNECT until the retainer is removed: CONNECT/CHARGE/CLEAN/DONE entry turns it on,
 * IDLE entry turns it off, and ERROR keeps it on only for faults that are not about
 * power (err_keeps_output). Every state with it on runs the source + current guards on
 * EVT_POLL, ERROR included.
 *
 * Presence: there is no presence pin. The retainer is "there" while valid UART frames
 * arrive (USART1 RX is always on). IDLE pulses VIN for PROBE_ON_MS every PROBE_PERIOD_MS
 * so a retainer that only talks on power reports in; any frame in IDLE -> CONNECT. With
 * the output on outside CONNECT/CHARGE (CLEAN, DONE, ERROR keeping it), no frame for
 * LINK_TIMEOUT_S means it was removed -> IDLE.
 *
 * Two timers, each tagged with a generation so an expiry already queued from
 * an earlier state is ignored:
 *   state_timer: IDLE VIN pulse end, CONNECT charge-not-started / Bluetooth-state hold,
 *                CLEAN UV time, ERROR hold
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

#define CONNECT_TIMEOUT_S   60      /* CONNECT: valid frames but no "charging" */
#define LINK_TIMEOUT_S      90      /* CONNECT/CHARGE: no valid frame at all */
#define BLUE_HOLD_MS        2000    /* CONNECT: Bluetooth state (blue) shows at least this
				     * long from the first frame before CHARGE/CLEAN */
#define UV_CLEAN_TIME_S     120
#define ERROR_HOLD_S        120     /* ERROR -> IDLE; not for the lid error (see error_run) */

/* IDLE presence probe: VIN (5 V on J5) on for PROBE_ON_MS every PROBE_PERIOD_MS. The
 * retainer must send a frame soon after VIN appears; RX is read the whole time, so a
 * frame after the pulse still counts. PROBE_MISS silent probes in a row = absent (only
 * used to clear the block after an error). */
#define PROBE_PERIOD_MS     5000
#define PROBE_ON_MS         1000
#define PROBE_MISS          2

/* Charge current (chg_imon_ua) backup checks, CONNECT/CHARGE. UART frames are the
 * primary source for charging/full/error; current only backs them up.
 * chg_imon_ua() reads 0 below ~5 mA (IMON offset floor), so "0" means no load on J5,
 * OR a wearable near the end of charge tapering below 5 mA: that is why removal also
 * needs frame silence. FRAME_SILENCE_MS must exceed the wearable's frame period. */
#define POLL_MS             1000    /* EVT_POLL period: USB-C rating + charge current */
#define POLL_LOG            1       /* 1: printk each poll reading (bench); 0: quiet */
#define IMON_CONFIRM        3       /* consecutive polls: zero current, IMON read errors */
#define OVER_CONFIRM        2       /* consecutive polls above the overcurrent limit */
#define I_CHG_MAX_UA        20000   /* wearable's max charge current */
#define OVER_MARGIN_PCT     25      /* J5 also carries the wearable's system load + IMON error */
#define I_OVER_UA           (I_CHG_MAX_UA * (100 + OVER_MARGIN_PCT) / 100)  /* 25 mA */
#define SRC_BUDGET_PCT      80      /* overcurrent limit also capped at this % of the USB-C
				     * rating, only when usbc_ma > 0 (board draws the rest) */
#define FRAME_SILENCE_MS    3000    /* CHARGE: no frame for this long + zero current -> removed */

/* USB-C source guard. The case has no battery, so a pulled cable just powers it down;
 * usbc_max_ma() <= 0 with power still present means a CC-less/bad cable or a bad source.
 * IDLE never leaves without a source; CONNECT/CHARGE/CLEAN fail after SRC_CONFIRM polls
 * in a row of 0 or -EIO. */
#define SRC_CONFIRM         3

/* DEBUG: 1 = trace every CONNECT function call (entry, each event, guards, Bluetooth LED,
 * advance/hold, timeouts, exit) as "[uptime ms] CONN ...". 0 = quiet. */
#define CONNECT_DEBUG       1

#define CTRACE(fmt, ...) do { \
	if (CONNECT_DEBUG) { \
		printk("[%u] CONN " fmt "\n", k_uptime_get_32(), ##__VA_ARGS__); \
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
	"IDLE", "CONNECT", "CHARGE", "CLEAN", "DONE", "ERROR",
};

static struct {
	struct smf_ctx ctx;                 /* must be first */
	struct event evt;                   /* event being handled */
	enum case_state cur;
	enum case_state next;               /* set by go() before exit runs, for exit actions */
	enum case_error err;
	uint8_t batt;                       /* last enum batt_level from a frame */
	bool got_frame;                     /* CONNECT: a valid frame has arrived (Bluetooth state known) */
	int64_t first_frame_at;             /* CONNECT: k_uptime_get() of the first frame, for BLUE_HOLD_MS */
	const struct smf_state *pending;    /* CONNECT: next state, waiting out BLUE_HOLD_MS */
	bool uv_on;
	uint8_t n_zero, n_over, n_err;      /* CONNECT/CHARGE: consecutive polls in each band */
	uint8_t n_src;                      /* CONNECT/CHARGE/CLEAN: consecutive polls, no source */
	uint32_t last_frame_ms;             /* k_uptime_get_32() of the last valid frame */
	bool heard;                         /* IDLE: a frame arrived since the last probe */
	uint8_t n_miss;                     /* IDLE: silent probes in a row */
	bool block_reconnect;               /* after an ERROR hold: wait until the retainer is gone */
	int usbc_ma;                        /* last EVT_POLL: usbc_max_ma() (0/500/1500/3000, <0 err) */
	int32_t imon_ua;                    /* last EVT_POLL: charge current, 0 while off, <0 err */
} sm;

/* SKIP_CLEAN, SKIP_CONNECT and SKIP_IDLE_GATE are in states.h (main.c uses SKIP_CLEAN too). */

static void go(enum case_state next)
{
	if (SKIP_CLEAN && next == STATE_CLEAN) {
		printk("State: CLEAN skipped (UV disabled)\n");
		next = STATE_DONE;
	}
	if (SKIP_CONNECT && next == STATE_CONNECT) {
		printk("State: CONNECT skipped\n");
		sm.batt = BATT_LEVEL_0;     /* CONNECT entry would have reset it */
		next = STATE_CHARGE;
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

/* ERROR keeps the charge output on only for faults that are not about power: the lid
 * (UV only) and a lost link. Cutting it would look like a removal to the retainer. */
static bool err_keeps_output(enum case_error err)
{
	return err == CASE_ERR_LID_OPEN_DURING_UV || err == CASE_ERR_LINK_TIMEOUT;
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
	sm.n_zero = sm.n_over = sm.n_err = sm.n_src = 0;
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

/* CONNECT/CHARGE/CLEAN, on EVT_POLL: USB-C source guard. -EIO counts as no source.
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

/* CONNECT/CHARGE, on EVT_POLL: checks every state with charge on shares. Returns true if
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
	led_set(LED_PAT_OFF);
	sm.err = CASE_ERR_NONE;
	sm.heard = true;            /* no earlier probe to count as a miss */
	sm.n_miss = 0;
	timer_start(&link_timer, &link_gen, K_NO_WAIT);     /* first probe now */
}

/* IDLE, link_timer every PROBE_PERIOD_MS: score the last probe, then pulse VIN (needs a
 * USB-C source unless SKIP_IDLE_GATE). The pulse ends on the state_timer. */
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
		go(STATE_CONNECT);      /* VIN stays on if mid-pulse: CONNECT turns it on */
		event_post_full(&sm.evt);   /* CONNECT handles this same frame */
		break;
	case EVT_LINK_TIMEOUT:
		if (timeout_is(EVT_LINK_TIMEOUT, link_gen)) {
			idle_probe();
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

/* CLEAN/DONE/ERROR with the output on: frames keep the link timer going; none for
 * LINK_TIMEOUT_S means the retainer was taken out. Returns true if it left the state. */
static bool removal_check(void)
{
	if (sm.evt.id == EVT_FRAME) {
		timer_start(&link_timer, &link_gen, K_SECONDS(LINK_TIMEOUT_S));
	} else if (timeout_is(EVT_LINK_TIMEOUT, link_gen)) {
		printk("Retainer gone\n");
		go(STATE_IDLE);
		return true;
	}
	return false;
}

/* ---- CONNECT ----------------------------------------------------------------------- */

static void connect_entry(void *o)
{
	sm.cur = STATE_CONNECT;
	sm.got_frame = false;
	sm.pending = NULL;
	sm.batt = BATT_LEVEL_0;
	led_set(LED_PAT_OFF);                       /* Bluetooth state unknown until the first frame */
	chg_set(true);
	timer_start(&state_timer, &state_gen, K_SECONDS(CONNECT_TIMEOUT_S));
	timer_start(&link_timer, &link_gen, K_SECONDS(LINK_TIMEOUT_S));
	imon_start();                               /* current > 0 = seated and drawing */
	CTRACE("entry: chg on, gen s%u l%u", state_gen, link_gen);
}

/* CONNECT, every valid frame: LED shows the wearable's Bluetooth state, solid blue if
 * connected (a transfer implies a connection), slow blue blink otherwise. led_set() is a
 * no-op if the pattern is unchanged. The first frame starts the BLUE_HOLD_MS hold. */
static void connect_show_ble(uint8_t ble)
{
	bool connected = ble == BLE_CONNECTED || ble == BLE_TRANSFERRING ||
			 ble == BLE_TRANSFER_COMPLETE;

	CTRACE("show_ble %u: %s%s", ble, connected ? "solid" : "blink",
	       sm.got_frame ? "" : ", 1st");
	if (!sm.got_frame) {
		sm.got_frame = true;
		sm.first_frame_at = k_uptime_get();
	}
	led_set(connected ? LED_PAT_CONNECTED : LED_PAT_BLE_DISCONNECTED);
}

/* Leave CONNECT for `next`, but only once the Bluetooth state has been visible for
 * BLUE_HOLD_MS since the first frame. Only called once got_frame is set. */
static void connect_advance(enum case_state next)
{
	int64_t left = BLUE_HOLD_MS - (k_uptime_get() - sm.first_frame_at);

	CTRACE("advance %s: hold %d ms", names[next], (int)left);
	if (left <= 0) {
		go(next);
		return;
	}
	sm.pending = &states[next];
	timer_start(&state_timer, &state_gen, K_MSEC(left));
}

static enum smf_state_result connect_run(void *o)
{
	/* evt: 1 LID_OPENED, 2 LID_CLOSED, 3 FRAME, 4 STATE_TIMEOUT, 5 LINK_TIMEOUT, 6 POLL */
	CTRACE("run: evt %u arg %u, frame %d, pend %d", sm.evt.id, sm.evt.arg,
	       sm.got_frame, sm.pending ? (int)(sm.pending - states) : -1);
	switch (sm.evt.id) {
	case EVT_FRAME:
		timer_start(&link_timer, &link_gen, K_SECONDS(LINK_TIMEOUT_S));
		sm.batt = sm.evt.batt;
		sm.last_frame_ms = k_uptime_get_32();
		CTRACE("frame: chg %u batt %u ble %u", sm.evt.chg, sm.evt.batt, sm.evt.ble);
		connect_show_ble(sm.evt.ble);
		if (sm.evt.chg == CHG_CHARGING) {
			connect_advance(STATE_CHARGE);
		} else if (sm.evt.chg == CHG_FULL) {
			connect_advance(STATE_CLEAN);     /* already full: skip CHARGE */
		} else if (sm.evt.chg == CHG_ERROR) {
			if (CONNECT_KEEP_VBUS) {
				CTRACE("chg err, ignored: VBUS stays on");
			} else {
				CTRACE("chg err -> WEARABLE");
				fail(CASE_ERR_WEARABLE);
			}
		} else {
			CTRACE("not charging");
		}
		break;
	case EVT_POLL:
		CTRACE("poll: %d mA, %d uA, n %u/%u/%u", sm.usbc_ma, (int)sm.imon_ua,
		       sm.n_src, sm.n_err, sm.n_over);
		if (src_guard() || imon_guard()) {
			CTRACE("guard: %s", sm.cur == STATE_CONNECT ? "imon err" : "fail");
			break;
		}
		if (sm.imon_ua > 0 && sm.got_frame && !sm.pending) {
			CTRACE("imon>0 -> CHARGE");
			/* Above the noise floor: seated and drawing. A presence signal only: it
			 * does not touch the LED (Bluetooth state is unknown without a frame), and
			 * counts as "charging" only once a frame has also arrived, since UART is
			 * the primary source for charge status. */
			connect_advance(STATE_CHARGE);
		}
		break;
	case EVT_STATE_TIMEOUT:
		if (timeout_is(EVT_STATE_TIMEOUT, state_gen)) {
			if (sm.pending) {
				CTRACE("hold done");
				go(sm.pending - states);
			} else {
				CTRACE("-> CHARGE_NOT_STARTED");
				fail(CASE_ERR_CHARGE_NOT_STARTED);
			}
		} else {
			CTRACE("stale s%u", state_gen);
		}
		break;
	case EVT_LINK_TIMEOUT:
		if (timeout_is(EVT_LINK_TIMEOUT, link_gen)) {
			CTRACE("-> LINK_TIMEOUT");
			fail(CASE_ERR_LINK_TIMEOUT);
		} else {
			CTRACE("stale l%u", link_gen);
		}
		break;
	}
	return SMF_EVENT_HANDLED;
}

static void timers_exit(void *o)
{
	timers_stop();
}

/* CONNECT/CHARGE exit: charge output off, except toward CHARGE/CLEAN/DONE or an ERROR
 * that keeps it (an EN off/on blip would restart the eFuse soft-start and brown out the
 * retainer). IDLE/ERROR entry decide again, so this is the second line. */
static void charging_exit(void *o)
{
	timers_stop();
	if (sm.cur == STATE_CONNECT) {
		CTRACE("exit -> %s", names[sm.next]);
	}
	bool keep = sm.next == STATE_CHARGE || sm.next == STATE_CLEAN || sm.next == STATE_DONE ||
		    (sm.next == STATE_ERROR && err_keeps_output(sm.err));

	if (!keep) {
		chg_set(false);
	}
}

/* ---- CHARGE ------------------------------------------------------------------------ */

static void charge_entry(void *o)
{
	sm.cur = STATE_CHARGE;
	chg_set(true);              /* already on from CONNECT; don't rely on it */
	show_batt();
	timer_start(&link_timer, &link_gen, K_SECONDS(LINK_TIMEOUT_S));
	imon_start();
}

/* CHARGE backup checks. "Full" comes only from a CHG_FULL frame: low or zero current
 * alone is NOT full (a tapering wearable reads 0 below the ~5 mA floor). Removal is
 * zero current AND no frame for FRAME_SILENCE_MS, for IMON_CONFIRM polls in a row. */
static void charge_imon(void)
{
	if (src_guard() || imon_guard()) {
		return;
	}
	bool silent = (uint32_t)(k_uptime_get_32() - sm.last_frame_ms) >= FRAME_SILENCE_MS;

	if (confirm(&sm.n_zero, sm.imon_ua == 0 && silent, IMON_CONFIRM)) {
		fail(CASE_ERR_REMOVED_EARLY);           /* no current, no frames: pulled out */
	}
}

static enum smf_state_result charge_run(void *o)
{
	switch (sm.evt.id) {
	case EVT_FRAME:
		timer_start(&link_timer, &link_gen, K_SECONDS(LINK_TIMEOUT_S));
		sm.batt = sm.evt.batt;
		sm.last_frame_ms = k_uptime_get_32();
		if (sm.evt.chg == CHG_FULL) {
			go(STATE_CLEAN);
		} else if (sm.evt.chg == CHG_ERROR) {
			fail(CASE_ERR_WEARABLE);
		} else {
			show_batt();
		}
		break;
	case EVT_POLL:
		charge_imon();
		break;
	case EVT_LINK_TIMEOUT:
		if (timeout_is(EVT_LINK_TIMEOUT, link_gen)) {
			fail(CASE_ERR_LINK_TIMEOUT);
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
	timer_start(&link_timer, &link_gen, K_SECONDS(LINK_TIMEOUT_S));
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
	timer_start(&link_timer, &link_gen, K_SECONDS(LINK_TIMEOUT_S));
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
	 * Power faults (overcurrent, CHG_ERROR, charge-not-started, IMON, removed, no source)
	 * cut the output; the lid and link errors keep it on, with the guards still running
	 * in error_run. */
	if (sm.err != CASE_ERR_INIT) {
		if (err_keeps_output(sm.err) && chg_is_on()) {
			imon_start();
			timer_start(&link_timer, &link_gen, K_SECONDS(LINK_TIMEOUT_S));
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
	/* Output still on (lid/link error): the guards keep running; a trip re-enters ERROR
	 * with the new fault (OVERCURRENT/IMON/NO_SOURCE), whose entry cuts the output. */
	if (chg_is_on() && (removal_check() ||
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
		 * (IDLE clears this after PROBE_MISS silent probes). A lost link is no fault. */
		sm.block_reconnect = !err_keeps_output(sm.err);
		go(STATE_IDLE);
	}
	return SMF_EVENT_HANDLED;
}

/* ---- Table + loop ------------------------------------------------------------------ */

static const struct smf_state states[STATE_COUNT] = {
	[STATE_IDLE]    = SMF_CREATE_STATE(idle_entry,    idle_run,    timers_exit, NULL, NULL),
	[STATE_CONNECT] = SMF_CREATE_STATE(connect_entry, connect_run, charging_exit, NULL, NULL),
	[STATE_CHARGE]  = SMF_CREATE_STATE(charge_entry,  charge_run,  charging_exit, NULL, NULL),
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
