#include "acq_thread.h"
#include "saadc_acq.h"
#include "bmi323_i2c.h"
#include "lead_monitor.h"
#include "posture.h"
#include "storage.h"
#include "tracking_system.h"
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include "nus.h"

#define ACQ_PACKET_HEADER          0x00U
#define ACQ_PACKET_HEADER_TRIGGER  0x01U
#define ACQ_PACKET_HEADER_LEAD_OFF 0x02U
#define ACQ_PACKET_HEADER_LEAD_ON  0x03U
#define ACQ_PACKET_TAIL            0x99U
#define ACQ_SEQ_OFFSET          1U
#define ACQ_ECG_OFFSET          5U
#define ACQ_ECG_SAMPLES         250U
#define ACQ_POSTURE_OFFSET      (ACQ_ECG_OFFSET + (ACQ_ECG_SAMPLES * sizeof(int16_t)))
#define ACQ_PACKET_SIZE         507U
#define ACQ_BMI_FIFO_BATCH      60U

/* Nominal 1.65 V baseline; verify against the actual board. */
#define ECG_BASELINE_ADC 1877

static const struct device *const ad8232_dev = DEVICE_DT_GET(DT_NODELABEL(ad8232));
static const struct device *const bmi323_dev = DEVICE_DT_GET(DT_NODELABEL(bmi323));

enum acquisition_state {
    ACQ_IDLE = 0,
    ACQ_WAIT_BUFFER,
    ACQ_WAIT_SAMPLE,
    ACQ_READ_SAMPLE,
    ACQ_SUBMIT,
    ACQ_DONE,
};

static struct {
    uint8_t current_state;
    bool has_buffer;
    bool has_sample;   /* Acquisition owns a completed ECG DMA buffer. */
    bool buffer_ready; /* The 2046-byte storage buffer is full. */
    bool done;         /* Queued for storage, not necessarily committed to Flash. */
} acq_app_flags = {
    .current_state = ACQ_IDLE,
};

static struct {
    struct k_msgq *free_queue;  /* Buffer pointers returned by storage. */
    struct k_msgq *ready_queue; /* Full buffer pointers handed to storage. */
    uint8_t *active_buffer;    /* Writable only while acquisition owns it. */
    size_t write_pos;          /* Next byte in the active storage buffer. */
    struct ad8232_buffer ecg_buffer; /* Keep until release succeeds. */
    /* Keep a complete packet while it crosses a storage-buffer boundary. */
    uint32_t packet_seq;
    uint8_t posture;
    struct bmi323_accel_sample bmi_fifo[ACQ_BMI_FIFO_BATCH];
    uint8_t packet[ACQ_PACKET_SIZE];
    uint16_t packet_remaining; /* Completed packet bytes still awaiting a copy. */
    bool ecg_copied;          /* Packet already holds ECG if a release needs retrying. */
    bool stream_running;      /* Sampling is paused when no storage buffer is available. */
    bool need_lead_on_header; /* Mark the first resumed packet after a lead-off pause. */
} acq_resources;


static atomic_t pending_marker;
static void on_ble_rx(struct bt_conn *conn, const uint8_t *const data, uint16_t len);
static struct bt_nus_cb marker_cb = {
    .received = on_ble_rx,
};
static void copy_pending_packet(void);
static void read_bmi_sample(void);
static int release_ecg_buffer(void);
static int stop_ecg_stream(void);
static void fsm_change_state(void);
static void fsm_handle_state(void);
static void idle_handler(void);
static void wait_buffer_handler(void);
static void wait_sample_handler(void);
static void read_sample_handler(void);
static void submit_handler(void);
static void done_handler(void);

int acquisition_init(void)
{
    if (!device_is_ready(ad8232_dev)) {
        return -ENODEV;
    }

    /* BMI is optional: an unavailable IMU must not prevent ECG acquisition. */
    if (!device_is_ready(bmi323_dev)) {
        printk("Acquisition: BMI unavailable; ECG remains enabled\n");
    } else {
        /* Poll one latest sample per ECG block; no data-ready flag is needed. */
        int err = bmi323_set_data_ready_callback(bmi323_dev, NULL);
        if (err != 0) {
            printk("Acquisition: BMI callback reset failed (%d)\n", err);
        }
    }
    (void)bt_init(&marker_cb);
    return 0;
}

void acquisition_thread(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p3);
    acq_resources.free_queue = p1;
    acq_resources.ready_queue = p2;

    if (p1 == NULL || p2 == NULL) {
        printk("Acquisition: invalid queues\n");
        return;
    }

    /* Handlers update flags before the FSM evaluates transitions. */
    while (1) {
        fsm_handle_state();
        fsm_change_state();
    }
}

/* DONE completes one buffer handoff; acquisition then requests another buffer. */
static void fsm_change_state(void)
{
    switch (acq_app_flags.current_state) {
    case ACQ_IDLE:
        acq_app_flags.current_state = ACQ_WAIT_BUFFER;
        break;

    case ACQ_WAIT_BUFFER:
        if (acq_app_flags.has_buffer) {
            acq_app_flags.current_state = ACQ_WAIT_SAMPLE;
        }
        break;

    case ACQ_WAIT_SAMPLE:
        if (acq_app_flags.has_sample) {
            acq_app_flags.current_state = ACQ_READ_SAMPLE;
        }
        break;

    case ACQ_READ_SAMPLE:
        acq_app_flags.current_state = acq_app_flags.buffer_ready ? ACQ_SUBMIT : ACQ_WAIT_SAMPLE;
        break;

    case ACQ_SUBMIT:
        if (acq_app_flags.done) {
            acq_app_flags.current_state = ACQ_DONE;
        }
        break;

    case ACQ_DONE:
        acq_app_flags.current_state = ACQ_IDLE;
        break;

    default:
        printk("Acquisition: invalid state %u\n",
               (unsigned int)acq_app_flags.current_state);
        break;
    }
    TRK_SET_ACQ_STATE(acq_app_flags.current_state);
}
/* Dispatch one handler; state changes are kept in fsm_change_state(). */
static void fsm_handle_state(void)
{
    switch (acq_app_flags.current_state) {
    case ACQ_IDLE:
        idle_handler();
        break;

    case ACQ_WAIT_BUFFER:
        wait_buffer_handler();
        break;

    case ACQ_WAIT_SAMPLE:
        wait_sample_handler();
        break;

    case ACQ_READ_SAMPLE:
        read_sample_handler();
        break;

    case ACQ_SUBMIT:
        submit_handler();
        break;

    case ACQ_DONE:
        done_handler();
        break;

    default:
        printk("Acquisition: invalid state %u\n",
               (unsigned int)acq_app_flags.current_state);
        break;
    }
    TRK_SET_ACQ_STATE(acq_app_flags.current_state);
}

static void read_bmi_sample(void)
{
    if (device_is_ready(bmi323_dev)) {
        size_t count = 0U;
        int err = bmi323_read_fifo_accel(bmi323_dev,
                                         acq_resources.bmi_fifo,
                                         ARRAY_SIZE(acq_resources.bmi_fifo),
                                         &count);
        if (err != 0) {
            printk("Acquisition: BMI FIFO read failed (%d)\n", err);
        } else {
            for (size_t i = 0U; i < count; i++) {
                uint8_t p = posture_update(acq_resources.bmi_fifo[i].x,
                                           acq_resources.bmi_fifo[i].y,
                                           acq_resources.bmi_fifo[i].z);
                if (p != POSTURE_UNKNOWN) {
                    acq_resources.posture = p;
                }
            }
        }
    }
    acq_resources.packet[ACQ_POSTURE_OFFSET] = acq_resources.posture;
}

static int stop_ecg_stream(void)
{
    int err = ad8232_stop(ad8232_dev);

    /* The driver disables triggers even when waiting for STOPPED times out. */
    acq_resources.stream_running = false;
    return err;
}

static int release_ecg_buffer(void)
{
    int err = ad8232_buffer_release(ad8232_dev, &acq_resources.ecg_buffer);

    if (err == 0) {
        /* A successful release transfers ownership; never read this pointer again. */
        acq_resources.ecg_buffer.samples = NULL;
        acq_resources.ecg_buffer.count = 0U;
    }
    return err;
}

/* Copy only what fits; retain the remainder for the next buffer, without padding. */
static void copy_pending_packet(void)
{
    /* No completed packet bytes are waiting to be copied. */
    if (acq_resources.packet_remaining == 0U) {
        return;
    }

    /* Free bytes = buffer capacity (2046) - bytes already written. */
    size_t available = STORAGE_BLOCK_DATA_SIZE - acq_resources.write_pos;
    size_t length = acq_resources.packet_remaining;

    /* Copy length = min(packet bytes remaining, free buffer bytes). */
    if (length > available) {
        length = available;
    }
    /* Source offset = packet size (118) - bytes not yet copied.
     * Example: 20 bytes remaining means copying resumes at byte 98.
     */
    size_t offset = ACQ_PACKET_SIZE - acq_resources.packet_remaining;

    /* Append at write_pos, starting from the first uncopied packet byte. */
    memcpy(acq_resources.active_buffer + acq_resources.write_pos,
           acq_resources.packet + offset, length);
    /* Advance the destination and subtract the bytes copied this time. */
    acq_resources.write_pos += length;
    acq_resources.packet_remaining -= length;

    /* A full buffer goes to storage; any packet remainder stays for the next one. */
    acq_app_flags.buffer_ready = (acq_resources.write_pos == STORAGE_BLOCK_DATA_SIZE);
}

static void idle_handler(void){
}

static void wait_buffer_handler(void)
{
    acq_app_flags.has_buffer = false;

    if (acq_resources.active_buffer == NULL) {
        /* Immediate handoffs keep hardware sampling running without a restart. */
        int err = k_msgq_get(acq_resources.free_queue,
                            &acq_resources.active_buffer, K_NO_WAIT);
        if (err != 0) {
            /* Without storage capacity, stop DMA before blocking for a buffer.
             * This intentionally creates a gap; packet remainder is retained.
             */
            if (acq_resources.stream_running) {
                TRK_INC_ACQ_DROP();
                TRK_EVENT("ACQ", "WRN", "DMA_PAUSE_NO_BUF", 1);
                err = stop_ecg_stream();
                if (err != 0) {
                    printk("Acquisition: ECG stop failed (%d)\n", err);
                    k_msleep(10);
                    return;
                }
            }
            err = k_msgq_get(acq_resources.free_queue,
                            &acq_resources.active_buffer, K_FOREVER);
            if (err != 0) {
                printk("Acquisition: get buffer failed (%d)\n", err);
                return;
            }
        }
        if (acq_resources.active_buffer == NULL) {
            printk("Acquisition: null buffer\n");
            return;
        }
        acq_resources.write_pos = 0U;
        acq_app_flags.buffer_ready = false;
        /* Finish a split packet before acquiring the next ECG block. */
        copy_pending_packet();
    }
    acq_app_flags.has_buffer = true;
}

static void wait_sample_handler(void)
{
    acq_app_flags.has_sample = false;

    /* A failed release must be retried before acquiring another buffer. */
    if (acq_resources.ecg_buffer.samples != NULL) {
        acq_app_flags.has_sample = true;
        return;
    }
    if (!acq_resources.stream_running) {
        if (!lead_monitor_is_ok()) {
            k_msleep(100);
            return;
        }
        int err = ad8232_start(ad8232_dev);
        if (err != 0) {
            printk("Acquisition: ECG start failed (%d)\n", err);
            k_msleep(10);
            return;
        }
        if (device_is_ready(bmi323_dev)) {
            (void)bmi323_fifo_flush(bmi323_dev);
        }
        acq_resources.stream_running = true;
    }

    /* Hardware collects 250 samples at 500 Hz; the thread waits about 500 ms. */
    int err = ad8232_buffer_get(ad8232_dev, &acq_resources.ecg_buffer, K_FOREVER);
    if (err != 0) {
        printk("Acquisition: ECG DMA receive failed (%d)\n", err);
        int stop_err = stop_ecg_stream();
        if (stop_err != 0) {
            printk("Acquisition: ECG stop failed (%d)\n", stop_err);
        }
        k_msleep(10);
        return;
    }
    acq_resources.ecg_copied = false;
    acq_app_flags.has_sample = true;
}

static void read_sample_handler(void)
{
    acq_app_flags.has_sample = false;

    if (acq_resources.ecg_buffer.count != ACQ_ECG_SAMPLES) {
        printk("Acquisition: unexpected ECG sample count (%u)\n",
               (unsigned int)acq_resources.ecg_buffer.count);
        int err = stop_ecg_stream();
        if (err != 0) {
            printk("Acquisition: ECG stop failed (%d)\n", err);
            return;
        }
        err = release_ecg_buffer();
        if (err != 0) {
            printk("Acquisition: ECG release failed (%d)\n", err);
        }
        return;
    }

    if (!acq_resources.ecg_copied) {
        for (size_t i = 0; i < ACQ_ECG_SAMPLES; i++) {
            /* DMA holds raw ADC counts; subtract the baseline exactly once. */
            int16_t ecg = acq_resources.ecg_buffer.samples[i] - ECG_BASELINE_ADC;
            sys_put_le16((uint16_t)ecg,
                         acq_resources.packet + ACQ_ECG_OFFSET + i * sizeof(int16_t));
        }
        acq_resources.ecg_copied = true;
    }

    /* Return DMA immediately after copying ECG, before BMI I2C or storage work. */
    int err = release_ecg_buffer();
    if (err != 0) {
        printk("Acquisition: ECG release failed (%d)\n", err);
        int stop_err = stop_ecg_stream();
        if (stop_err != 0) {
            printk("Acquisition: ECG stop failed (%d)\n", stop_err);
        }
        /* Keep the descriptor and copied packet for a safe release retry. */
        return;
    }

    uint8_t header = ACQ_PACKET_HEADER;

    if (!lead_monitor_is_ok()) {
        header = ACQ_PACKET_HEADER_LEAD_OFF;
        acq_resources.need_lead_on_header = true;
        (void)stop_ecg_stream();
        TRK_EVENT("ACQ", "WRN", "LEAD_OFF", 0);
    } else if (acq_resources.need_lead_on_header) {
        header = ACQ_PACKET_HEADER_LEAD_ON;
        acq_resources.need_lead_on_header = false;
        TRK_EVENT("ACQ", "INF", "LEAD_ON", 0);
    } else {
        uint8_t marker = (uint8_t)atomic_set(&pending_marker, 0);
        if (marker != 0U) {
            header = marker;
            TRK_EVENT("ACQ", "INF", "TRIGGER_MARKED", marker);
        }
    }

    acq_resources.packet[0] = header;
    sys_put_le32(acq_resources.packet_seq++, acq_resources.packet + ACQ_SEQ_OFFSET);
    read_bmi_sample();
    acq_resources.packet[ACQ_PACKET_SIZE - 1U] = ACQ_PACKET_TAIL;
    acq_resources.packet_remaining = ACQ_PACKET_SIZE;
    acq_resources.ecg_copied = false;
    TRK_INC_ACQ_PKT();
    copy_pending_packet();
}

static void submit_handler(void)
{
    /* The queue copies a pointer, not the payload; stop writing after success. */
    int err = k_msgq_put(acq_resources.ready_queue,
                        &acq_resources.active_buffer, K_MSEC(1));

    acq_app_flags.done = (err == 0);
    if (err != 0) {
        printk("Acquisition: submit failed (%d)\n", err);
        return;
    }
}

static void done_handler(void)
{
    /* Storage owns the submitted buffer; retain any packet remainder. */
    acq_resources.active_buffer = NULL;
    acq_resources.write_pos = 0U;
    acq_app_flags.has_buffer = false;
    acq_app_flags.has_sample = false;
    acq_app_flags.buffer_ready = false;
    acq_app_flags.done = false;
}


static void on_ble_rx(struct bt_conn *conn, const uint8_t *const data, uint16_t len)
{
    if (data == NULL || len != 6U || data[0] != 0xB0U) {
        return;
    }

    /* Check CRC16-ITU-T over first 4 bytes: TYPE(1) + SEQ(2) + CODE(1). */
    if (crc16_itu_t(0xFFFFU, data, 4U) != sys_get_le16(data + 4U)) {
        return;
    }

    uint8_t code = data[3];
    if (code != 0U) {
        atomic_set(&pending_marker, code);
    }

    /* Build 6-byte ACK: 0xB1 + SEQ(LE) + STATUS(0x00) + CRC16(LE). */
    uint8_t ack[6];
    ack[0] = 0xB1U;
    ack[1] = data[1];
    ack[2] = data[2];
    ack[3] = 0x00U;
    sys_put_le16(crc16_itu_t(0xFFFFU, ack, 4U), ack + 4U);

    (void)bt_nus_send(conn, ack, sizeof(ack));
}