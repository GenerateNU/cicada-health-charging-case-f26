/*
 * Retainer -> case UART link (USART1 RX only, alias case-uart).
 *
 * ISR: drain the RX FIFO into a ring buffer, post one EVT_UART_RX (until the
 * thread has caught up). Thread: uart_link_process() reassembles and checks
 * frames and posts each valid one as EVT_FRAME.
 */
#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/ring_buffer.h>
#include "uart.h"
#include "events.h"

#define RX_RING_SIZE 32     /* > 4 frames; the thread drains it well within one frame time */

static const struct device *const uart = DEVICE_DT_GET(DT_ALIAS(case_uart));

RING_BUF_DECLARE(rx_ring, RX_RING_SIZE);
static atomic_t rx_pending;          /* EVT_UART_RX already in the queue */

/* Parser state: thread context only */
static uint8_t frame[CASE_LINK_FRAME_LEN];
static uint8_t frame_len;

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
		ring_buf_put(&rx_ring, tmp, n);     /* full: excess bytes dropped, CRC catches it */
	}
	if (!ring_buf_is_empty(&rx_ring) && !atomic_set(&rx_pending, 1) &&
	    event_post(EVT_UART_RX, 0) != 0) {
		atomic_set(&rx_pending, 0);          /* queue full: retry on the next byte */
	}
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
	return 0;
}

static void frame_emit(void)
{
	struct event e = {
		.id = EVT_FRAME,
		.batt = frame[2],
		.chg = (frame[5] & ERR_PMIC) ? CHG_ERROR : frame[3],
	};
	/* frame[4] (BLE state) is parsed by nothing yet: no LED for it. */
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

	if (frame_check() == 0) {
		frame_emit();
		frame_len = 0;
		return;
	}

	/* Bad frame: resync on the next SYNC byte inside it, if any */
	uint8_t *s = memchr(&frame[1], CASE_LINK_SYNC, CASE_LINK_FRAME_LEN - 1);

	frame_len = s ? (uint8_t)(&frame[CASE_LINK_FRAME_LEN] - s) : 0;
	memmove(frame, s, frame_len);
}

void uart_link_process(void)
{
	uint8_t buf[8];
	uint32_t n;

	/* Clear first: bytes arriving while we drain post a new EVT_UART_RX */
	atomic_set(&rx_pending, 0);

	do {
		unsigned int key = irq_lock();     /* ISR is the producer */

		n = ring_buf_get(&rx_ring, buf, sizeof(buf));
		irq_unlock(key);

		for (uint32_t i = 0; i < n; i++) {
			parse_byte(buf[i]);
		}
	} while (n);
}

int case_uart_init(void)
{
	if (!device_is_ready(uart)) {
		return -ENODEV;
	}
	return uart_irq_callback_user_data_set(uart, uart_isr, NULL);
}

void case_uart_rx_enable(bool enable)
{
	uart_irq_rx_disable(uart);
	if (enable) {
		uint8_t dummy;

		while (uart_fifo_read(uart, &dummy, 1) == 1) {
			/* drop whatever arrived while disabled */
		}
		ring_buf_reset(&rx_ring);
		atomic_set(&rx_pending, 0);
		frame_len = 0;
		uart_irq_rx_enable(uart);
	}
}
