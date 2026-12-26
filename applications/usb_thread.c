#include "usb_thread.h"
#include "storage.h"
#include "tracking_system.h"
#include "usb_cdc.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/printk.h>

/* Wire framing: SOF(2) + TYPE(1) + SEQ(2) + LEN(2) + PAYLOAD + CRC16(2). */
#define USB_SOF_0                0xAAU
#define USB_SOF_1                0x55U
#define USB_CMD_FRAME_SIZE       7U
#define USB_DATA_HEADER_SIZE     7U
#define USB_END_FRAME_SIZE       13U

#define USB_TYPE_DATA            0x02U
#define USB_TYPE_END             0x05U

#define USB_CMD_READ_STORAGE     0xAAU
#define USB_CMD_ACK_ERASE        0xA0U
#define USB_CMD_NACK             0xA1U
#define USB_CMD_ACK_KEEP         0xA2U

#define READ_STORAGE_MAX_RETRIES 10U
#define STORAGE_LOCK_TIMEOUT_MS  5000U
#define USB_TX_TIMEOUT_MS        3000U
#define USB_END_ACK_TIMEOUT_MS   5000U
#define USB_LOG_DRAIN_DELAY_MS   20U

enum usb_rx_code {
	USB_RX_NONE = 0,
	USB_RX_READ_STORAGE,
	USB_RX_ACK_ERASE,
	USB_RX_ACK_KEEP,
	USB_RX_NACK,
};

enum usb_app_state {
	USB_IDLE = 0,
	USB_START_SESSION,
	USB_STREAM_PAGES,
	USB_WAIT_END_ACK,
	USB_DONE,
};

struct usb_rx_event {
	uint16_t seq;
	uint8_t code;
};

/* Bounded command queue fed from UART RX ISR. */
K_MSGQ_DEFINE(usb_rx_queue, sizeof(struct usb_rx_event), 4, _Alignof(struct usb_rx_event));

/* Single reusable 2048-byte Flash page buffer (2046 B payload + 2 B Flash CRC). */
static uint8_t read_page[STORAGE_BLOCK_SIZE];

/* ISR-only RX frame collector; never accessed from thread context after init. */
static struct {
	uint8_t buf[USB_CMD_FRAME_SIZE];
	uint8_t pos;
} rx_parser;

static struct {
	uint8_t state;
	bool storage_locked;
	bool logs_muted;
	bool erased;
	bool failed;
	uint32_t storage_end;
	uint32_t page_offset;
	uint32_t pages_sent;
	uint16_t seq;
	uint16_t end_seq;
	int64_t end_deadline;
} session;

static int decode_command(const uint8_t *frame, uint16_t *seq_out)
{
	uint16_t recv_crc = sys_get_le16(frame + 5U);
	uint16_t calc_crc = crc16_itu_t(0xFFFFU, frame + 2U, 3U);

	if (calc_crc != recv_crc) {
		return -EBADMSG;
	}

	int code;

	switch (frame[2]) {
	case USB_CMD_READ_STORAGE:
		code = USB_RX_READ_STORAGE;
		break;
	case USB_CMD_ACK_ERASE:
		code = USB_RX_ACK_ERASE;
		break;
	case USB_CMD_ACK_KEEP:
		code = USB_RX_ACK_KEEP;
		break;
	case USB_CMD_NACK:
		code = USB_RX_NACK;
		break;
	default:
		return -EINVAL;
	}

	*seq_out = sys_get_le16(frame + 3U);
	return code;
}

/* Parse 7-byte SOF-framed commands incrementally in ISR context. */
static void on_usb_rx(const uint8_t *data, size_t len)
{
	for (size_t i = 0U; i < len; i++) {
		uint8_t b = data[i];

		if (rx_parser.pos == 0U) {
			if (b == USB_SOF_0) {
				rx_parser.buf[0] = b;
				rx_parser.pos = 1U;
			}
			continue;
		}

		if (rx_parser.pos == 1U) {
			if (b == USB_SOF_1) {
				rx_parser.buf[1] = b;
				rx_parser.pos = 2U;
			} else if (b == USB_SOF_0) {
				rx_parser.buf[0] = b;
				rx_parser.pos = 1U;
			} else {
				rx_parser.pos = 0U;
			}
			continue;
		}

		rx_parser.buf[rx_parser.pos++] = b;
		if (rx_parser.pos == USB_CMD_FRAME_SIZE) {
			uint16_t seq = 0U;
			int code = decode_command(rx_parser.buf, &seq);

			rx_parser.pos = 0U;
			if (code > 0) {
				struct usb_rx_event evt = {
					.seq = seq,
					.code = (uint8_t)code,
				};

				(void)k_msgq_put(&usb_rx_queue, &evt, K_NO_WAIT);
			}
		}
	}
}

/*
 * Read one page into read_page and verify its stored Flash CRC16.
 * Returns 0 on valid data page, 1 on erased page, or negative errno on failure.
 */
static int read_verified_page(uint32_t offset)
{
	int err = -EIO;

	if (offset % STORAGE_BLOCK_SIZE != 0U) {
		return -EINVAL;
	}

	for (uint8_t attempt = 0U; attempt < READ_STORAGE_MAX_RETRIES; attempt++) {
		err = storage_read(offset, read_page, sizeof(read_page));
		if (err == 0) {
			bool erased = true;

			for (size_t j = 0U; j < sizeof(read_page); j++) {
				if (read_page[j] != 0xFFU) {
					erased = false;
					break;
				}
			}
			if (erased) {
				return 1;
			}

			/* Match the CRC16-CCITT written by storage_write(). */
			uint16_t calc_crc = crc16_ccitt(0xFFFFU, read_page,
							STORAGE_BLOCK_DATA_SIZE);
			uint16_t stored_crc = sys_get_le16(read_page + STORAGE_BLOCK_DATA_SIZE);

			if (calc_crc == stored_crc) {
				return 0;
			}
			err = -EBADMSG;
		} else if (err == -EINVAL || err == -ERANGE || err == -EWOULDBLOCK) {
			return err;
		}

		if (attempt + 1U < READ_STORAGE_MAX_RETRIES) {
			k_msleep(10);
		}
	}

	return err;
}

static int send_data_page(uint16_t seq)
{
	uint8_t header[USB_DATA_HEADER_SIZE];

	header[0] = USB_SOF_0;
	header[1] = USB_SOF_1;
	header[2] = USB_TYPE_DATA;
	sys_put_le16(seq, header + 3U);
	sys_put_le16((uint16_t)STORAGE_BLOCK_DATA_SIZE, header + 5U);

	int err = usb_cdc_write(header, sizeof(header), USB_TX_TIMEOUT_MS);

	if (err != 0) {
		return err;
	}

	/* Reuse the 2-byte Flash CRC already verified at read_page[2046..2047]. */
	return usb_cdc_write(read_page, sizeof(read_page), USB_TX_TIMEOUT_MS);
}

static int send_end_frame(uint16_t seq, uint32_t total_pages)
{
	uint8_t frame[USB_END_FRAME_SIZE];

	frame[0] = USB_SOF_0;
	frame[1] = USB_SOF_1;
	frame[2] = USB_TYPE_END;
	sys_put_le16(seq, frame + 3U);
	sys_put_le16(4U, frame + 5U);
	sys_put_le32(total_pages, frame + 7U);

	uint16_t crc = crc16_ccitt(0xFFFFU, frame + 2U, 9U);

	sys_put_le16(crc, frame + 11U);

	int err = usb_cdc_write(frame, sizeof(frame), USB_TX_TIMEOUT_MS);

	if (err != 0) {
		return err;
	}

	return usb_cdc_flush(USB_TX_TIMEOUT_MS);
}

static void handle_start_session(struct k_mutex *storage_mutex)
{
	if (storage_mutex == NULL) {
		session.failed = true;
		session.state = USB_DONE;
		return;
	}

	int err = k_mutex_lock(storage_mutex, K_MSEC(STORAGE_LOCK_TIMEOUT_MS));

	if (err != 0) {
		printk("[USB_THREAD] Storage lock failed: %d\n", err);
		session.failed = true;
		session.state = USB_DONE;
		return;
	}
	session.storage_locked = true;

	err = storage_get_data_size(&session.storage_end);
	if (err != 0 || (session.storage_end % STORAGE_BLOCK_SIZE) != 0U) {
		printk("[USB_THREAD] Invalid storage extent: err=%d, size=%u\n",
		       err, (unsigned int)session.storage_end);
		session.failed = true;
		session.state = USB_DONE;
		return;
	}

	/* Silence console logs and tracking before writing binary frames. */
	TRK_PAUSE();
	usb_cdc_mute_logs(true);
	session.logs_muted = true;
	k_msleep(USB_LOG_DRAIN_DELAY_MS);

	/* Drop any stale commands queued before this session started. */
	k_msgq_purge(&usb_rx_queue);

	session.page_offset = 0U;
	session.pages_sent = 0U;
	session.erased = false;
	session.failed = false;
	session.state = USB_STREAM_PAGES;
}

static void handle_stream_pages(void)
{
	while (session.page_offset < session.storage_end) {
		struct usb_rx_event evt;

		if (!usb_cdc_is_connected()) {
			session.failed = true;
			session.state = USB_DONE;
			return;
		}

		/* Allow the host to abort mid-stream without waiting for EOF. */
		if (k_msgq_get(&usb_rx_queue, &evt, K_NO_WAIT) == 0 &&
		    evt.code == USB_RX_NACK) {
			session.failed = true;
			session.state = USB_DONE;
			return;
		}

		int ret = read_verified_page(session.page_offset);

		if (ret == 1) {
			session.page_offset += STORAGE_BLOCK_SIZE;
			continue;
		}
		if (ret != 0) {
			session.failed = true;
			session.state = USB_DONE;
			return;
		}

		int err = send_data_page(session.seq);

		if (err != 0) {
			session.failed = true;
			session.state = USB_DONE;
			return;
		}

		TRK_ADD_USB_TX(STORAGE_BLOCK_DATA_SIZE);
		session.seq++;
		session.pages_sent++;
		session.page_offset += STORAGE_BLOCK_SIZE;
	}

	session.end_seq = session.seq;
	if (send_end_frame(session.end_seq, session.pages_sent) != 0) {
		session.failed = true;
		session.state = USB_DONE;
		return;
	}

	session.end_deadline = k_uptime_get() + USB_END_ACK_TIMEOUT_MS;
	session.state = USB_WAIT_END_ACK;
}

static void handle_wait_end_ack(void)
{
	while (true) {
		if (!usb_cdc_is_connected()) {
			session.failed = true;
			session.state = USB_DONE;
			return;
		}

		int64_t remaining = session.end_deadline - k_uptime_get();

		if (remaining <= 0) {
			TRK_INC_USB_ERR();
			session.failed = true;
			session.state = USB_DONE;
			return;
		}

		struct usb_rx_event evt;
		uint32_t wait_ms = (remaining > 100) ? 100U : (uint32_t)remaining;

		if (k_msgq_get(&usb_rx_queue, &evt, K_MSEC(wait_ms)) != 0) {
			continue;
		}

		if (evt.code == USB_RX_NACK) {
			TRK_INC_USB_ERR();
			session.failed = true;
			session.state = USB_DONE;
			return;
		}

		if (evt.seq != session.end_seq) {
			continue;
		}

		if (evt.code == USB_RX_ACK_ERASE) {
			int err = storage_erase_all_datas();

			if (err != 0) {
				TRK_INC_USB_ERR();
				session.failed = true;
			} else {
				session.erased = true;
				TRK_SET_FLASH_BYTES(0U);
			}
			session.seq++;
			session.state = USB_DONE;
			return;
		}

		if (evt.code == USB_RX_ACK_KEEP) {
			session.seq++;
			session.state = USB_DONE;
			return;
		}
	}
}

static void handle_done(struct k_mutex *storage_mutex)
{
	if (session.failed) {
		usb_cdc_reset_tx();
	}

	if (session.storage_locked) {
		int err = k_mutex_unlock(storage_mutex);

		if (err != 0) {
			k_sleep(K_MSEC(100));
			return;
		}
		session.storage_locked = false;
	}

	if (session.logs_muted) {
		usb_cdc_mute_logs(false);
		TRK_RESUME();
		session.logs_muted = false;
	}

	if (session.failed) {
		TRK_EVENT("USB", "WRN", "SESSION_ABORT", (int32_t)session.pages_sent);
	} else {
		TRK_EVENT("USB", "INF",
			  session.erased ? "SESSION_ERASED" : "SESSION_KEPT",
			  (int32_t)session.pages_sent);
	}

	session.seq++;
	session.storage_end = 0U;
	session.page_offset = 0U;
	session.pages_sent = 0U;
	session.erased = false;
	session.failed = false;
	session.state = USB_IDLE;
}

int usb_thread_init(void)
{
	rx_parser.pos = 0U;
	session.state = USB_IDLE;
	session.storage_locked = false;
	session.logs_muted = false;

	int err = usb_cdc_init(on_usb_rx);

	if (err != 0) {
		printk("[USB_THREAD] USB CDC init failed: %d\n", err);
		return err;
	}

	printk("[USB_THREAD] USB CDC initialized\n");
	return 0;
}

void usb_thread(void *p1, void *p2, void *p3)
{
	struct k_mutex *storage_mutex = (struct k_mutex *)p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (1) {
		TRK_SET_USB_STATE(session.state);

		switch (session.state) {
		case USB_IDLE: {
			struct usb_rx_event evt;

			if (k_msgq_get(&usb_rx_queue, &evt, K_FOREVER) == 0 &&
			    evt.code == USB_RX_READ_STORAGE) {
				session.state = USB_START_SESSION;
			}
			break;
		}
		case USB_START_SESSION:
			handle_start_session(storage_mutex);
			break;
		case USB_STREAM_PAGES:
			handle_stream_pages();
			break;
		case USB_WAIT_END_ACK:
			handle_wait_end_ack();
			break;
		case USB_DONE:
			handle_done(storage_mutex);
			break;
		default:
			session.state = USB_IDLE;
			break;
		}
	}
}
