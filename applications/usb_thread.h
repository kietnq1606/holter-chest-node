#ifndef APPLICATIONS_USB_THREAD_H_
#define APPLICATIONS_USB_THREAD_H_

/* Initialize USB CDC ACM RX/TX before starting worker threads. */
int usb_thread_init(void);

/* Entry point for the USB Flash-dump worker thread; p1 must be storage_mutex. */
void usb_thread(void *p1, void *p2, void *p3);

#endif /* APPLICATIONS_USB_THREAD_H_ */
