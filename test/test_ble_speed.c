#include "nus.h"
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/printk.h>

/* Adjust total virtual transfer size for bench speed tests (e.g. 256 KiB or 1 MiB). */
#define TEST_TOTAL_BYTES        (256U * 1024U * 1024U)
#define TEST_FIXED_BUF_SIZE     2046U

/* Wire protocol matching applications/ble_thread.c and HolterSync. */
#define BLE_MAX_RETRIES         5U
#define BLE_PACKET_SIZE         244U
#define BLE_DATA_SIZE           242U
#define BLE_HEADER_SIZE         4U
#define BLE_PAYLOAD_SIZE        (BLE_DATA_SIZE - BLE_HEADER_SIZE)
#define BLE_TYPE_DATA           0x02U
#define BLE_TYPE_END            0x05U
#define BLE_ACK_TIMEOUT_MS      2000
#define READ_STORAGE_CMD        0xAAU
#define REPLY_ACK               0xA0U
#define REPLY_NACK              0xA1U

enum rx_code {
	RX_DISCONNECTED = 0,
	RX_READ_STORAGE,
	RX_ACK,
	RX_NACK,
};

enum test_ble_state {
	STATE_IDLE = 0,
	STATE_SEND_FRAME,
	STATE_WAIT_REPLY,
	STATE_DONE,
};

struct rx_event {
	struct bt_conn *conn;
	uint16_t seq;
	uint8_t code;
};

/* Distinct queue name avoids colliding with global ble_rx_queue in ble_thread.c. */
K_MSGQ_DEFINE(ble_test_rx_queue, sizeof(struct rx_event), 4, _Alignof(struct rx_event));

/* Fixed reusable buffer in RAM; no SPI Flash or PCB peripherals are accessed. */
static uint8_t fixed_buf[TEST_FIXED_BUF_SIZE];

static struct {
	enum test_ble_state state;
	struct bt_conn *conn;
	uint32_t bytes_acked;
	uint16_t seq;
	uint16_t payload_len;
	uint8_t retry_count;
	uint32_t total_retries;
	int64_t start_ms;
	int64_t deadline_ms;
	bool frame_ready;
	bool sending_end;
	bool failed;
	uint8_t packet[BLE_PACKET_SIZE];
} session;

static void fill_fixed_buffer(void)
{
	for (size_t i = 0; i < sizeof(fixed_buf); i++) {
		fixed_buf[i] = (uint8_t)(i & 0xFFU);
	}
}

static int decode_command(const uint8_t *data, uint16_t len, uint16_t *seq_out)
{
	if (data == NULL || seq_out == NULL || len != 5U) {
		return -EINVAL;
	}

	uint16_t recv_crc = sys_get_le16(data + 3U);
	uint16_t calc_crc = crc16_itu_t(0xFFFFU, data, 3U);

	if (calc_crc != recv_crc) {
		return -EBADMSG;
	}

	int code;
	switch (data[0]) {
	case READ_STORAGE_CMD:
		code = RX_READ_STORAGE;
		break;
	case REPLY_ACK:
		code = RX_ACK;
		break;
	case REPLY_NACK:
		code = RX_NACK;
		break;
	default:
		return -EINVAL;
	}

	*seq_out = sys_get_le16(data + 1U);
	return code;
}

static void enqueue_event(struct bt_conn *conn, uint8_t code, uint16_t seq)
{
	struct rx_event evt = {
		.conn = bt_conn_ref(conn),
		.seq = seq,
		.code = code,
	};

	if (k_msgq_put(&ble_test_rx_queue, &evt, K_NO_WAIT) != 0) {
		bt_conn_unref(evt.conn);
		printk("[BLE_TEST] RX queue full\n");
	}
}

static void on_connected(struct bt_conn *conn)
{
	printk("[BLE_TEST] Connected (mtu=%u)\n", (unsigned int)bt_gatt_get_mtu(conn));
}

static void on_disconnected(struct bt_conn *conn, uint8_t reason)
{
	printk("[BLE_TEST] Disconnected (reason=0x%02x)\n", (unsigned int)reason);
	enqueue_event(conn, RX_DISCONNECTED, 0U);
}

static void on_received(struct bt_conn *conn, const uint8_t *const data, uint16_t len)
{
	uint16_t seq = 0U;
	int code = decode_command(data, len, &seq);

	if (code < 0) {
		printk("[BLE_TEST] Invalid RX cmd (%d)\n", code);
		return;
	}
	enqueue_event(conn, (uint8_t)code, seq);
}

static struct bt_nus_cb test_nus_callbacks = {
	.connected = on_connected,
	.disconnected = on_disconnected,
	.received = on_received,
	.sent = NULL,
	.send_enabled = NULL,
};

static void build_next_frame(void)
{
	memset(session.packet, 0, sizeof(session.packet));

	if (session.bytes_acked >= TEST_TOTAL_BYTES) {
		session.sending_end = true;
		session.payload_len = 0U;
		session.packet[0] = BLE_TYPE_END;
	} else {
		uint32_t remaining = TEST_TOTAL_BYTES - session.bytes_acked;
		uint16_t chunk = (remaining < BLE_PAYLOAD_SIZE) ?
				 (uint16_t)remaining : (uint16_t)BLE_PAYLOAD_SIZE;
		uint32_t offset = session.bytes_acked % TEST_FIXED_BUF_SIZE;
		uint16_t first = (uint16_t)MIN((uint32_t)chunk, TEST_FIXED_BUF_SIZE - offset);

		memcpy(session.packet + BLE_HEADER_SIZE, fixed_buf + offset, first);
		if (first < chunk) {
			memcpy(session.packet + BLE_HEADER_SIZE + first,
			       fixed_buf, chunk - first);
		}

		session.sending_end = false;
		session.payload_len = chunk;
		session.packet[0] = BLE_TYPE_DATA;
	}

	sys_put_le16(session.seq, session.packet + 1U);
	session.packet[3] = (uint8_t)session.payload_len;

	uint16_t crc = crc16_itu_t(0xFFFFU, session.packet, BLE_DATA_SIZE);

	sys_put_le16(crc, session.packet + BLE_DATA_SIZE);
	session.frame_ready = true;
}

static void handle_send_frame(void)
{
	if (session.conn == NULL) {
		session.failed = true;
		session.state = STATE_DONE;
		return;
	}

	uint16_t mtu = bt_gatt_get_mtu(session.conn);
	if (mtu < BLE_PACKET_SIZE + 3U) {
		printk("[BLE_TEST] MTU too small: %u\n", (unsigned int)mtu);
		session.failed = true;
		session.state = STATE_DONE;
		return;
	}

	if (!session.frame_ready) {
		build_next_frame();
	}

	int err = bt_nus_send(session.conn, session.packet, sizeof(session.packet));
	if (err != 0) {
		printk("[BLE_TEST] Send failed: %d\n", err);
		session.failed = true;
		session.state = STATE_DONE;
		return;
	}

	session.deadline_ms = k_uptime_get() + BLE_ACK_TIMEOUT_MS;
	session.state = STATE_WAIT_REPLY;
}

static void finish_session(void)
{
	if (!session.failed) {
		int64_t elapsed = k_uptime_get() - session.start_ms;
		uint32_t elapsed_ms = (elapsed > 0) ? (uint32_t)elapsed : 1U;
		/* Integer KiB/s * 10: (bytes * 10000) / (1024 * elapsed_ms). */
		uint32_t kbps_x10 = (uint32_t)(((uint64_t)session.bytes_acked * 10000ULL) /
					       (1024ULL * elapsed_ms));

		printk("[BLE_TEST] Done: bytes=%u, ms=%u, speed=%u.%u KB/s, retries=%u\n",
		       (unsigned int)session.bytes_acked,
		       (unsigned int)elapsed_ms,
		       (unsigned int)(kbps_x10 / 10U),
		       (unsigned int)(kbps_x10 % 10U),
		       (unsigned int)session.total_retries);
	} else {
		printk("[BLE_TEST] Aborted at bytes=%u/%u, retries=%u\n",
		       (unsigned int)session.bytes_acked,
		       (unsigned int)TEST_TOTAL_BYTES,
		       (unsigned int)session.total_retries);
	}

	if (session.conn != NULL) {
		bt_conn_unref(session.conn);
		session.conn = NULL;
	}

	session.seq++;
	session.bytes_acked = 0U;
	session.payload_len = 0U;
	session.retry_count = 0U;
	session.total_retries = 0U;
	session.frame_ready = false;
	session.sending_end = false;
	session.failed = false;
	session.state = STATE_IDLE;
}

int main(void)
{
	fill_fixed_buffer();

	/* Allow USB CDC ACM console to reconnect before printing banner. */
	k_msleep(3000);

	int err = bt_init(&test_nus_callbacks);
	if (err != 0) {
		printk("[BLE_TEST] BLE init failed: %d\n", err);
		return err;
	}

	printk("[BLE_TEST] Waiting for BLE connection (fixed payload=%u B)\n",
	       (unsigned int)TEST_TOTAL_BYTES);

	while (1) {
		struct rx_event evt;
		k_timeout_t timeout = K_NO_WAIT;

		if (session.state == STATE_IDLE) {
			timeout = K_FOREVER;
		} else if (session.state == STATE_WAIT_REPLY) {
			int64_t rem = session.deadline_ms - k_uptime_get();
			timeout = (rem > 0) ? K_MSEC(rem) : K_NO_WAIT;
		}

		if (k_msgq_get(&ble_test_rx_queue, &evt, timeout) == 0) {
			if (evt.code == RX_READ_STORAGE && session.state == STATE_IDLE) {
				session.conn = evt.conn;
				evt.conn = NULL;
				session.bytes_acked = 0U;
				session.retry_count = 0U;
				session.total_retries = 0U;
				session.frame_ready = false;
				session.sending_end = false;
				session.failed = false;
				session.start_ms = k_uptime_get();
				session.state = STATE_SEND_FRAME;
				printk("[BLE_TEST] Start transfer: %u B\n",
				       (unsigned int)TEST_TOTAL_BYTES);
			} else if (evt.conn == session.conn) {
				if (evt.code == RX_DISCONNECTED) {
					session.failed = true;
					session.state = STATE_DONE;
				} else if (session.state == STATE_WAIT_REPLY &&
					   evt.seq == session.seq) {
					if (evt.code == RX_ACK) {
						session.seq++;
						session.retry_count = 0U;
						session.frame_ready = false;
						if (session.sending_end) {
							session.state = STATE_DONE;
						} else {
							session.bytes_acked += session.payload_len;
							session.state = STATE_SEND_FRAME;
						}
					} else if (evt.code == RX_NACK) {
						session.total_retries++;
						if (session.retry_count >= BLE_MAX_RETRIES) {
							session.failed = true;
							session.state = STATE_DONE;
						} else {
							session.retry_count++;
							session.state = STATE_SEND_FRAME;
						}
					}
				}
			}

			if (evt.conn != NULL) {
				bt_conn_unref(evt.conn);
			}
		} else if (session.state == STATE_WAIT_REPLY &&
			   k_uptime_get() >= session.deadline_ms) {
			session.total_retries++;
			if (session.retry_count >= BLE_MAX_RETRIES) {
				printk("[BLE_TEST] ACK timeout limit at seq=%u\n",
				       (unsigned int)session.seq);
				session.failed = true;
				session.state = STATE_DONE;
			} else {
				session.retry_count++;
				session.state = STATE_SEND_FRAME;
			}
		}

		if (session.state == STATE_SEND_FRAME) {
			handle_send_frame();
		}
		if (session.state == STATE_DONE) {
			finish_session();
		}
	}

	return 0;
}
