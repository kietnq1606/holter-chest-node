#include "storage.h"
#include "usb_cdc.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/printk.h>

/* Default 5000 pages (~10 MiB); increase to 51200 (~100 MiB) for full-scale test. */
#define TEST_TOTAL_PAGES        5000U

/* Wire protocol matching applications/usb_thread.c and Until/usb_dump.py. */
#define USB_SOF_0               0xAAU
#define USB_SOF_1               0x55U
#define USB_CMD_FRAME_SIZE      7U
#define USB_DATA_HEADER_SIZE    7U
#define USB_END_FRAME_SIZE      13U
#define USB_TYPE_DATA           0x02U
#define USB_TYPE_END            0x05U
#define USB_CMD_READ_STORAGE    0xAAU
#define USB_CMD_ACK_ERASE       0xA0U
#define USB_CMD_NACK            0xA1U
#define USB_CMD_ACK_KEEP        0xA2U
#define USB_TX_TIMEOUT_MS       3000U
#define USB_END_ACK_TIMEOUT_MS  5000U

enum test_rx_code {
	TEST_RX_READ_STORAGE = 1,
	TEST_RX_ACK_ERASE,
	TEST_RX_ACK_KEEP,
	TEST_RX_NACK,
};

struct test_rx_event {
	uint16_t seq;
	uint8_t code;
};

/* Distinct queue name avoids colliding with usb_rx_queue in usb_thread.c. */
K_MSGQ_DEFINE(usb_test_rx_queue, sizeof(struct test_rx_event), 4, _Alignof(struct test_rx_event));

/* Precomputed valid 2048-byte Flash page in RAM (2046 B payload + 2 B CRC16). */
static uint8_t fixed_page[STORAGE_BLOCK_SIZE];

static struct {
	uint8_t buf[USB_CMD_FRAME_SIZE];
	uint8_t pos;
} test_rx_parser;

static void init_fixed_page(void)
{
	for (size_t i = 0U; i < STORAGE_BLOCK_DATA_SIZE; i++) {
		fixed_page[i] = (uint8_t)(i & 0xFFU);
	}
	uint16_t crc = crc16_ccitt(0xFFFFU, fixed_page, STORAGE_BLOCK_DATA_SIZE);

	sys_put_le16(crc, fixed_page + STORAGE_BLOCK_DATA_SIZE);
}

static int decode_cmd(const uint8_t *frame, uint16_t *seq_out)
{
	uint16_t recv_crc = sys_get_le16(frame + 5U);
	uint16_t calc_crc = crc16_itu_t(0xFFFFU, frame + 2U, 3U);

	if (calc_crc != recv_crc) {
		return -EBADMSG;
	}

	int code;

	switch (frame[2]) {
	case USB_CMD_READ_STORAGE:
		code = TEST_RX_READ_STORAGE;
		break;
	case USB_CMD_ACK_ERASE:
		code = TEST_RX_ACK_ERASE;
		break;
	case USB_CMD_ACK_KEEP:
		code = TEST_RX_ACK_KEEP;
		break;
	case USB_CMD_NACK:
		code = TEST_RX_NACK;
		break;
	default:
		return -EINVAL;
	}

	*seq_out = sys_get_le16(frame + 3U);
	return code;
}

static void on_test_usb_rx(const uint8_t *data, size_t len)
{
	for (size_t i = 0U; i < len; i++) {
		uint8_t b = data[i];

		if (test_rx_parser.pos == 0U) {
			if (b == USB_SOF_0) {
				test_rx_parser.buf[0] = b;
				test_rx_parser.pos = 1U;
			}
			continue;
		}
		if (test_rx_parser.pos == 1U) {
			if (b == USB_SOF_1) {
				test_rx_parser.buf[1] = b;
				test_rx_parser.pos = 2U;
			} else if (b == USB_SOF_0) {
				test_rx_parser.buf[0] = b;
				test_rx_parser.pos = 1U;
			} else {
				test_rx_parser.pos = 0U;
			}
			continue;
		}

		test_rx_parser.buf[test_rx_parser.pos++] = b;
		if (test_rx_parser.pos == USB_CMD_FRAME_SIZE) {
			uint16_t seq = 0U;
			int code = decode_cmd(test_rx_parser.buf, &seq);

			test_rx_parser.pos = 0U;
			if (code > 0) {
				struct test_rx_event evt = {
					.seq = seq,
					.code = (uint8_t)code,
				};

				(void)k_msgq_put(&usb_test_rx_queue, &evt, K_NO_WAIT);
			}
		}
	}
}

static int run_speed_session(uint16_t *seq_io)
{
	uint8_t header[USB_DATA_HEADER_SIZE];
	uint8_t end_frame[USB_END_FRAME_SIZE];
	uint16_t seq = *seq_io;
	uint32_t sent_pages = 0U;
	int err = 0;

	usb_cdc_mute_logs(true);
	k_msleep(20);
	k_msgq_purge(&usb_test_rx_queue);

	int64_t start_ms = k_uptime_get();

	header[0] = USB_SOF_0;
	header[1] = USB_SOF_1;
	header[2] = USB_TYPE_DATA;
	sys_put_le16((uint16_t)STORAGE_BLOCK_DATA_SIZE, header + 5U);

	for (uint32_t p = 0U; p < TEST_TOTAL_PAGES; p++) {
		struct test_rx_event evt;

		if (k_msgq_get(&usb_test_rx_queue, &evt, K_NO_WAIT) == 0 &&
		    evt.code == TEST_RX_NACK) {
			err = -ECANCELED;
			break;
		}

		sys_put_le16(seq, header + 3U);
		err = usb_cdc_write(header, sizeof(header), USB_TX_TIMEOUT_MS);
		if (err != 0) {
			break;
		}
		err = usb_cdc_write(fixed_page, sizeof(fixed_page), USB_TX_TIMEOUT_MS);
		if (err != 0) {
			break;
		}

		seq++;
		sent_pages++;
	}

	uint16_t end_seq = seq;

	if (err == 0) {
		end_frame[0] = USB_SOF_0;
		end_frame[1] = USB_SOF_1;
		end_frame[2] = USB_TYPE_END;
		sys_put_le16(end_seq, end_frame + 3U);
		sys_put_le16(4U, end_frame + 5U);
		sys_put_le32(sent_pages, end_frame + 7U);
		sys_put_le16(crc16_ccitt(0xFFFFU, end_frame + 2U, 9U), end_frame + 11U);

		err = usb_cdc_write(end_frame, sizeof(end_frame), USB_TX_TIMEOUT_MS);
		if (err == 0) {
			err = usb_cdc_flush(USB_TX_TIMEOUT_MS);
		}
	}

	int64_t tx_done_ms = k_uptime_get();

	if (err == 0) {
		int64_t deadline = tx_done_ms + USB_END_ACK_TIMEOUT_MS;
		bool acked = false;

		while (k_uptime_get() < deadline) {
			struct test_rx_event evt;
			int64_t rem = deadline - k_uptime_get();
			uint32_t wait_ms = (rem > 100) ? 100U : (uint32_t)rem;

			if (k_msgq_get(&usb_test_rx_queue, &evt, K_MSEC(wait_ms)) == 0) {
				if (evt.code == TEST_RX_NACK) {
					err = -ECANCELED;
					break;
				}
				if (evt.seq == end_seq &&
				    (evt.code == TEST_RX_ACK_ERASE ||
				     evt.code == TEST_RX_ACK_KEEP)) {
					acked = true;
					break;
				}
			}
		}
		if (err == 0 && !acked) {
			err = -ETIMEDOUT;
		}
	}

	if (err != 0) {
		usb_cdc_reset_tx();
	}

	usb_cdc_mute_logs(false);

	int64_t elapsed = tx_done_ms - start_ms;
	uint32_t elapsed_ms = (elapsed > 0) ? (uint32_t)elapsed : 1U;
	uint64_t total_bytes = (uint64_t)sent_pages * STORAGE_BLOCK_DATA_SIZE;
	uint32_t kbps_x10 = (uint32_t)((total_bytes * 10000ULL) / (1024ULL * elapsed_ms));

	printk("[USB_TEST] %s: pages=%u, bytes=%u, ms=%u, speed=%u.%u KB/s (err=%d)\n",
	       (err == 0) ? "Done" : "Aborted",
	       (unsigned int)sent_pages,
	       (unsigned int)total_bytes,
	       (unsigned int)elapsed_ms,
	       (unsigned int)(kbps_x10 / 10U),
	       (unsigned int)(kbps_x10 % 10U),
	       err);

	*seq_io = (uint16_t)(seq + 1U);
	return err;
}

int main(void)
{
	init_fixed_page();

	/* Allow host USB CDC ACM port to enumerate before printing banner. */
	k_msleep(3000);

	int err = usb_cdc_init(on_test_usb_rx);

	if (err != 0) {
		printk("[USB_TEST] USB CDC init failed: %d\n", err);
		return err;
	}

	printk("[USB_TEST] Ready: %u pages (%u B payload)\n",
	       (unsigned int)TEST_TOTAL_PAGES,
	       (unsigned int)(TEST_TOTAL_PAGES * STORAGE_BLOCK_DATA_SIZE));

	uint16_t seq = 0U;

	while (1) {
		struct test_rx_event evt;

		if (k_msgq_get(&usb_test_rx_queue, &evt, K_FOREVER) == 0 &&
		    evt.code == TEST_RX_READ_STORAGE) {
			(void)run_speed_session(&seq);
		}
	}

	return 0;
}
