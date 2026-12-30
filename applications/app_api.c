#include "app_api.h"
#include <stdint.h>
#include <errno.h>
#include <zephyr/kernel.h>
#include "acq_thread.h"
#include "storage_thread.h"
#include "usb_thread.h"
#include "storage.h"
#include "debug_io.h"
#include "battery_monitor.h"
#include "lead_monitor.h"
#include "tracking_system.h"


#define ACQ_STACK_SIZE     1024
#define STORAGE_STACK_SIZE 1536
#define USB_STACK_SIZE     2048

/* Lower values have higher priority. */
#define ACQ_PRIORITY       4
#define STORAGE_PRIORITY   6
#define USB_APP_PRIORITY   5

/* Allocate a separate static stack for each thread. */
K_THREAD_STACK_DEFINE(acq_stack, ACQ_STACK_SIZE);
K_THREAD_STACK_DEFINE(storage_stack, STORAGE_STACK_SIZE);
K_THREAD_STACK_DEFINE(usb_stack, USB_STACK_SIZE);

K_MUTEX_DEFINE(storage_lock);

// buffer (2046Bytes) use to save data of ad8232 and bmi323
static uint8_t buffer_a[STORAGE_BLOCK_DATA_SIZE];
static uint8_t buffer_b[STORAGE_BLOCK_DATA_SIZE];
// queue use for writign data into buffer
K_MSGQ_DEFINE(free_queue, sizeof(uint8_t *), 2, __alignof__(uint8_t *));
// queue use for reading data from buffer to write into storage
K_MSGQ_DEFINE(ready_queue, sizeof(uint8_t *), 2, __alignof__(uint8_t *));

/* Kernel thread control blocks. */
static struct k_thread acq_tcb;
static struct k_thread storage_tcb;
static struct k_thread usb_tcb;
/* Lifecycle calls are main-thread-only; never seed or start the pool twice. */
static bool system_initialized;
static bool system_started;

int system_init(void)
{
    int err;

    if (system_initialized) {
        return -EALREADY;
    }
    err = storage_thread_init();
    if (err != 0) {
        return err;
    }

    err = acquisition_init();
    if (err != 0) {
        return err;
    }

    err = debug_io_init();
    if (err != 0) {
        return err;
    }

    err = battery_monitor_init();
    if (err != 0) {
        return err;
    }

    err = lead_monitor_init();
    if (err != 0) {
        return err;
    }

    err = usb_thread_init();
    if (err != 0) {
        return err;
    }

    /* Queue copies pointers only. Each static buffer enters the pool once. */
    uint8_t *buffer = buffer_a;

    err = k_msgq_put(&free_queue, &buffer, K_NO_WAIT);
    if (err != 0) {
        return err;
    }
    buffer = buffer_b;
    err = k_msgq_put(&free_queue, &buffer, K_NO_WAIT);
    if (err != 0) {
        k_msgq_purge(&free_queue);
        return err;
    }
    uint32_t init_flash_bytes = 0U;

    (void)storage_get_data_size(&init_flash_bytes);
    TRK_INIT(&free_queue, &ready_queue, init_flash_bytes);

    system_initialized = true;
    return 0;
}



void system_run(){
    if (!system_initialized || system_started) {
        return;
    }
    system_started = true;
    /* storage_thread */
    k_thread_create(
        &storage_tcb,
        storage_stack,
        K_THREAD_STACK_SIZEOF(storage_stack),
        storage_thread, 
        &storage_lock, &free_queue, &ready_queue,
        STORAGE_PRIORITY,
        0,
        K_FOREVER
    );

    /* acquisition_thread */
    k_thread_create(
        &acq_tcb,
        acq_stack,
        K_THREAD_STACK_SIZEOF(acq_stack),
        acquisition_thread,
        &free_queue, &ready_queue, NULL,
        ACQ_PRIORITY,
        0,
        K_FOREVER
    );

    k_thread_create(
        &usb_tcb,
        usb_stack,
        K_THREAD_STACK_SIZEOF(usb_stack),
        usb_thread,
        &storage_lock, NULL, NULL,
        USB_APP_PRIORITY,
        0,
        K_FOREVER
    );

    /* Start order does not guarantee initialization completion. */
    k_thread_start(&storage_tcb);
    /* Acquisition starts immediately and waits when no free buffer is available. */
    k_thread_start(&acq_tcb);
    k_thread_start(&usb_tcb);
    TRK_START();
    battery_monitor_start();
    lead_monitor_start();

}
