#ifndef STATES_H
#define STATES_H

/* Case state machine (Zephyr SMF, flat). Inputs arrive only as events (events.h)
 * on one queue; sm_run() is the single consumer and the only code that changes state. */

enum case_state {
	STATE_IDLE = 0,     /* no device; UV off, charging off */
	STATE_CONNECT,      /* device detected; charging on, waiting for the wearable's frames */
	STATE_CHARGE,       /* wearable charging; LED shows battery level */
	STATE_CLEAN,        /* charged; UV on while lid closed + device present */
	STATE_DONE,         /* charged + cleaned; "ready" */
	STATE_ERROR,        /* UV and charging off; red */
	STATE_COUNT
};

enum case_error {
	CASE_ERR_NONE = 0,
	CASE_ERR_LID_OPEN_DURING_UV,    /* clears when the lid closes again (back to CLEAN) */
	CASE_ERR_WEARABLE,              /* overcharge / error frame */
	CASE_ERR_CHARGE_NOT_STARTED,    /* CONNECT: frames, but never "charging" */
	CASE_ERR_REMOVED_EARLY,         /* device removed during CONNECT or CHARGE */
	CASE_ERR_LINK_TIMEOUT,          /* CONNECT/CHARGE: no valid frame for LINK_TIMEOUT_S */
};

/* Runs the state machine forever on the calling thread. */
void sm_run(void);

#endif
