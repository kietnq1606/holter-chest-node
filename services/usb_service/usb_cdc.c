#include "usb_cdc.h"

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/ring_buffer.h>

#if IS_ENABLED(CONFIG_LOG_BACKEND_UART)
#include <zephyr/logging/log_backend.h>
#include <zephyr/logging/log_ctrl.h>
#endif

#if IS_ENABLED(CONFIG_PRINTK)
#include <zephyr/sys/printk-hooks.h>
#endif

/* Two full Flash pages allow SPI reads to overlap USB Bulk IN transfers. */
#define USB_CDC_TX_RING_SIZE  4096U
#define USB_CDC_RX_CHUNK_SIZE 64U
#define USB_CDC_TX_CHUNK_SIZE 64U
#define USB_CDC_POLL_SLICE_MS 20U

static const struct device *const cdc_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));

RING_BUF_DECLARE(usb_tx_rb, USB_CDC_TX_RING_SIZE);
K_SEM_DEFINE(usb_tx_space_sem, 0, 1);
K_SEM_DEFINE(usb_tx_done_sem, 0, 1);

static struct k_spinlock usb_tx_lock;
static uint32_t usb_tx_gen;
static usb_cdc_rx_cb_t registered_rx_cb;
static bool cdc_initialized;
static bool logs_muted;

#if IS_ENABLED(CONFIG_LOG_BACKEND_UART)
static const struct log_backend *uart_log_backend;
#endif

#if IS_ENABLED(CONFIG_PRINTK)
static int (*saved_printk_hook)(int c);

static int null_printk_out(int c)
{
	return c;
}
#endif

static void usb_cdc_isr(const struct device *dev, void *user_data)
{
	ARG_UNUSED(user_data);

	if (uart_irq_update(dev) == 0) {
		return;
	}

	while (uart_irq_rx_ready(dev) > 0) {
		uint8_t rx_buf[USB_CDC_RX_CHUNK_SIZE];
		int n = uart_fifo_read(dev, rx_buf, sizeof(rx_buf));

		if (n <= 0) {
			break;
		}
		if (registered_rx_cb != NULL) {
			registered_rx_cb(rx_buf, (size_t)n);
		}
	}

	while (uart_irq_tx_ready(dev) > 0) {
		uint8_t tx_buf[USB_CDC_TX_CHUNK_SIZE];
		uint32_t avail;
		uint32_t gen;
		k_spinlock_key_t key = k_spin_lock(&usb_tx_lock);

		gen = usb_tx_gen;
		avail = ring_buf_peek(&usb_tx_rb, tx_buf, sizeof(tx_buf));
		k_spin_unlock(&usb_tx_lock, key);

		if (avail == 0U) {
			uart_irq_tx_disable(dev);
			k_sem_give(&usb_tx_done_sem);
			k_sem_give(&usb_tx_space_sem);
			break;
		}

		int filled = uart_fifo_fill(dev, tx_buf, avail);

		if (filled <= 0) {
			/* USB endpoint FIFO is full; wait for the next TX ready IRQ. */
			break;
		}

		key = k_spin_lock(&usb_tx_lock);
		if (gen == usb_tx_gen) {
			(void)ring_buf_get(&usb_tx_rb, NULL, (uint32_t)filled);
		}
		k_spin_unlock(&usb_tx_lock, key);
		k_sem_give(&usb_tx_space_sem);
	}
}

int usb_cdc_init(usb_cdc_rx_cb_t rx_cb)
{
	if (!device_is_ready(cdc_dev)) {
		return -ENODEV;
	}

	registered_rx_cb = rx_cb;
	ring_buf_reset(&usb_tx_rb);

#if IS_ENABLED(CONFIG_LOG_BACKEND_UART)
	uart_log_backend = log_backend_get_by_name("log_backend_uart");
#endif

	int err = uart_irq_callback_user_data_set(cdc_dev, usb_cdc_isr, NULL);

	if (err != 0) {
		return err;
	}

	uart_irq_rx_enable(cdc_dev);
	cdc_initialized = true;
	return 0;
}

bool usb_cdc_is_connected(void)
{
	if (!cdc_initialized) {
		return false;
	}

#if IS_ENABLED(CONFIG_UART_LINE_CTRL)
	uint32_t dtr = 0U;
	int err = uart_line_ctrl_get(cdc_dev, UART_LINE_CTRL_DTR, &dtr);

	if (err == 0) {
		return dtr != 0U;
	}
	if (err != -ENOSYS) {
		return false;
	}
#endif
	return true;
}

int usb_cdc_write(const uint8_t *data, size_t len, uint32_t timeout_ms)
{
	if (!cdc_initialized || (data == NULL && len > 0U)) {
		return -EINVAL;
	}

	size_t sent = 0U;
	int64_t deadline = k_uptime_get() + (int64_t)timeout_ms;

	while (sent < len) {
		if (!usb_cdc_is_connected()) {
			return -ENOTCONN;
		}

		k_spinlock_key_t key = k_spin_lock(&usb_tx_lock);
		uint32_t put = ring_buf_put(&usb_tx_rb, data + sent, (uint32_t)(len - sent));

		k_spin_unlock(&usb_tx_lock, key);

		if (put > 0U) {
			sent += put;
			uart_irq_tx_enable(cdc_dev);
			continue;
		}

		/* Ensure TX IRQ is active before waiting for space. */
		uart_irq_tx_enable(cdc_dev);

		int64_t remaining = deadline - k_uptime_get();

		if (remaining <= 0) {
			return -ETIMEDOUT;
		}

		uint32_t wait_ms = (remaining > USB_CDC_POLL_SLICE_MS) ?
				   USB_CDC_POLL_SLICE_MS : (uint32_t)remaining;
		(void)k_sem_take(&usb_tx_space_sem, K_MSEC(wait_ms));
	}

	return 0;
}

int usb_cdc_flush(uint32_t timeout_ms)
{
	if (!cdc_initialized) {
		return -EINVAL;
	}

	int64_t deadline = k_uptime_get() + (int64_t)timeout_ms;

	while (true) {
		k_spinlock_key_t key = k_spin_lock(&usb_tx_lock);
		bool empty = ring_buf_is_empty(&usb_tx_rb);

		k_spin_unlock(&usb_tx_lock, key);
		if (empty) {
			break;
		}
		if (!usb_cdc_is_connected()) {
			return -ENOTCONN;
		}

		uart_irq_tx_enable(cdc_dev);

		int64_t remaining = deadline - k_uptime_get();

		if (remaining <= 0) {
			return -ETIMEDOUT;
		}

		uint32_t wait_ms = (remaining > USB_CDC_POLL_SLICE_MS) ?
				   USB_CDC_POLL_SLICE_MS : (uint32_t)remaining;
		(void)k_sem_take(&usb_tx_done_sem, K_MSEC(wait_ms));
	}

	return 0;
}

void usb_cdc_reset_tx(void)
{
	if (!cdc_initialized) {
		return;
	}

	uart_irq_tx_disable(cdc_dev);
	k_spinlock_key_t key = k_spin_lock(&usb_tx_lock);

	usb_tx_gen++;
	ring_buf_reset(&usb_tx_rb);
	k_spin_unlock(&usb_tx_lock, key);
}

void usb_cdc_mute_logs(bool mute)
{
	if (mute == logs_muted) {
		return;
	}

	if (mute) {
#if IS_ENABLED(CONFIG_LOG_BACKEND_UART)
		log_flush();
		if (uart_log_backend != NULL) {
			log_backend_disable(uart_log_backend);
		}
#endif
#if IS_ENABLED(CONFIG_PRINTK)
		saved_printk_hook = __printk_get_hook();
		__printk_hook_install(null_printk_out);
#endif
		logs_muted = true;
	} else {
#if IS_ENABLED(CONFIG_PRINTK)
		if (saved_printk_hook != NULL) {
			__printk_hook_install(saved_printk_hook);
		}
#endif
#if IS_ENABLED(CONFIG_LOG_BACKEND_UART)
		if (uart_log_backend != NULL) {
			log_backend_enable(uart_log_backend,
					   uart_log_backend->cb->ctx,
					   CONFIG_LOG_DEFAULT_LEVEL);
		}
#endif
		logs_muted = false;
	}
}
