/*
 * Retainer -> case UART link (USART1 RX only, alias case-uart).
 *
 * ISR: drain the RX FIFO into a ring buffer and wake the UART thread; nothing else.
 * UART thread: reassemble and check frames, post each valid one as EVT_FRAME to
 * the state machine. Retainer data beyond status frames gets handled here later.
 */
#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/ring_buffer.h>
#include "uart.h"
#include "events.h"
#include "states.h"

/* DEBUG: 1 = printk everything from the retainer: raw RX bytes, every decoded frame
 * (valid or not, with the reason), and bytes dropped on a full ring buffer.
 * 0 = quiet. Adds console traffic on every frame. */
#define UART_DEBUG        1
#define UART_LOG          (UART_DEBUG || LISTEN_ONLY)   /* LISTEN_ONLY: states.h */

#define RX_RING_SIZE      32    /* > 4 frames; the thread drains it well within one frame time */
#define UART_STACK_SIZE   (UART_LOG ? 768 : 512)    /* printk needs the extra room */
#define UART_PRIORITY     4     /* above the state machine (5): frames are parsed promptly */

static const struct device *const uart = DEVICE_DT_GET(DT_ALIAS(case_uart));

RING_BUF_DECLARE(rx_ring, RX_RING_SIZE);
static K_SEM_DEFINE(rx_sem, 0, 1);  /* ISR -> thread: bytes waiting */

/* Parser state: thread context only */
static uint8_t frame[CASE_LINK_FRAME_LEN];
static uint8_t frame_len;

static volatile uint32_t rx_dropped;    /* UART_LOG: bytes lost on a full ring (ISR) */

static void uart_isr(const struct device *dev, void *user_data)
{
	ARG_UNUSED(user_data);
	uint8_t tmp[8];

	if (!uart_irq_update(dev)) {
		return;
	}
	while (uart_irq_rx_ready(dev)) {
		int n = uart_fifo_read(dev, tmp, sizeof(tmp));

		if (n <= 0) {
			break;
		}
		uint32_t put = ring_buf_put(&rx_ring, tmp, n);  /* full: excess dropped, CRC catches it */

		if (UART_LOG && put < (uint32_t)n) {
			rx_dropped += n - put;
		}
	}
	k_sem_give(&rx_sem);
}

/* frame[] holds CASE_LINK_FRAME_LEN bytes starting with SYNC. 0 = valid. */
static int frame_check(void)
{
	if (frame[1] != CASE_LINK_VERSION) {
		return -ENOTSUP;                    /* retainer firmware mismatch */
	}
	if ((uint8_t)crc16_ccitt(0xFF, &frame[1], 5) != frame[6]) {
		return -EBADMSG;
	}
	if (frame[2] > BATT_LEVEL_100 || frame[3] > CHG_ERROR) {
		return -ERANGE;                     /* CRC ok but values unknown to this firmware */
	}
	return 0;
}

#if UART_LOG
static const char *const chg_names[] = { "not charging", "charging", "full", "error" };
static const char *const ble_names[] = { "off", "advertising", "connected", "transferring",
					 "transfer complete" };

static void debug_rx(const uint8_t *b, uint32_t n)
{
	printk("UART RX %u B:", (unsigned)n);
	for (uint32_t i = 0; i < n; i++) {
		printk(" %02x", b[i]);
	}
	printk("\n");
	if (rx_dropped) {
		printk("UART RX: %u B dropped (ring full)\n", (unsigned)rx_dropped);
		rx_dropped = 0;
	}
}

/* frame[] is complete; ret = frame_check() */
static void debug_frame(int ret)
{
	static const char *const why[] = { "ok", "bad version", "bad CRC", "value out of range" };
	int w = ret == 0 ? 0 : ret == -ENOTSUP ? 1 : ret == -EBADMSG ? 2 : 3;

	printk("UART FRAME %s: ver %u batt %u%% chg %u (%s) ble %u (%s) err 0x%02x crc %02x\n",
	       why[w], frame[1], frame[2] * 25, frame[3],
	       frame[3] < ARRAY_SIZE(chg_names) ? chg_names[frame[3]] : "?",
	       frame[4], frame[4] < ARRAY_SIZE(ble_names) ? ble_names[frame[4]] : "?",
	       frame[5], frame[6]);
	if (ret == 0 && frame[5]) {
		printk("UART FRAME errors:%s%s%s%s%s\n",
		       (frame[5] & ERR_AFE) ? " AFE" : "", (frame[5] & ERR_FLASH) ? " FLASH" : "",
		       (frame[5] & ERR_PMIC) ? " PMIC(->CHG_ERROR)" : "",
		       (frame[5] & ERR_BLE) ? " BLE" : "", (frame[5] & ERR_WDT_RESET) ? " WDT_RESET" : "");
	}
}
#else
static inline void debug_rx(const uint8_t *b, uint32_t n) { ARG_UNUSED(b); ARG_UNUSED(n); }
static inline void debug_frame(int ret) { ARG_UNUSED(ret); }
#endif

static void frame_emit(void)
{
	struct event e = {
		.id = EVT_FRAME,
		.batt = frame[2],
		.chg = (frame[5] & ERR_PMIC) ? CHG_ERROR : frame[3],
		.ble = frame[4],    /* not range-checked: an unknown value just reads as "not connected" */
	};
	event_post_full(&e);
}

static void parse_byte(uint8_t b)
{
	if (frame_len == 0 && b != CASE_LINK_SYNC) {
		return;                             /* hunt for start of frame */
	}
	frame[frame_len++] = b;
	if (frame_len < CASE_LINK_FRAME_LEN) {
		return;
	}

	int ret = frame_check();

	debug_frame(ret);
	if (ret == 0) {
		frame_emit();
		frame_len = 0;
		return;
	}

	/* Bad frame: resync on the next SYNC byte inside it, if any */
	uint8_t *s = memchr(&frame[1], CASE_LINK_SYNC, CASE_LINK_FRAME_LEN - 1);

	frame_len = s ? (uint8_t)(&frame[CASE_LINK_FRAME_LEN] - s) : 0;
	memmove(frame, s, frame_len);
}

static void uart_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1); ARG_UNUSED(p2); ARG_UNUSED(p3);
	uint8_t buf[8];
	uint32_t n;

	while (1) {
		k_sem_take(&rx_sem, K_FOREVER);
		do {
			unsigned int key = irq_lock();     /* ISR is the producer */

			n = ring_buf_get(&rx_ring, buf, sizeof(buf));
			irq_unlock(key);

			if (n) {
				debug_rx(buf, n);
			}

			for (uint32_t i = 0; i < n; i++) {
				parse_byte(buf[i]);
			}
		} while (n);
	}
}

K_THREAD_DEFINE(uart_tid, UART_STACK_SIZE, uart_thread, NULL, NULL, NULL,
		UART_PRIORITY, 0, 0);

int case_uart_init(void)
{
	uint8_t dummy;
	int ret;

	if (!device_is_ready(uart)) {
		return -ENODEV;
	}
	ret = uart_irq_callback_user_data_set(uart, uart_isr, NULL);
	if (ret) {
		return ret;
	}
	while (uart_fifo_read(uart, &dummy, 1) == 1) {
		/* drop whatever arrived before init */
	}
	/* Always on: frames outside CONNECT/CHARGE/CLEAN are ignored by the state machine */
	uart_irq_rx_enable(uart);
	return 0;
}
