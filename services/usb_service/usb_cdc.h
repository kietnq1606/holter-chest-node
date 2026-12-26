#ifndef USB_CDC_H_
#define USB_CDC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Invoked from UART RX ISR context; keep handler bounded and non-blocking. */
typedef void (*usb_cdc_rx_cb_t)(const uint8_t *data, size_t len);

/* Bind the console USB CDC ACM device and enable interrupt-driven RX. */
int usb_cdc_init(usb_cdc_rx_cb_t rx_cb);

/* Queue bytes into the TX ring buffer; blocks until queued, timeout, or DTR drop. */
int usb_cdc_write(const uint8_t *data, size_t len, uint32_t timeout_ms);

/* Wait until all queued TX bytes have been handed to the USB CDC FIFO. */
int usb_cdc_flush(uint32_t timeout_ms);

/* Discard any unsent bytes in the TX ring buffer after an aborted transfer. */
void usb_cdc_reset_tx(void);

/* Return true when the host asserts DTR (or when line control is unsupported). */
bool usb_cdc_is_connected(void);

/* Mute or restore console logging and printk on the shared CDC ACM port. */
void usb_cdc_mute_logs(bool mute);

#endif /* USB_CDC_H_ */
