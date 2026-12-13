#include "debug_io.h"
#include "saadc_acq.h"
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

#define BAT_DIVIDER_R1            10U
#define BAT_DIVIDER_R2            10U

#define BAT_MAX_MV                4200U
#define BAT_MIN_MV                3000U
#define BAT_LOW_THRESHOLD         40U

#define BAT_CHECK_PERIOD_MS       5000U
#define BAT_BLINK_PERIOD_MS       1000U

static const struct device *const ad8232_dev = DEVICE_DT_GET(DT_NODELABEL(ad8232));
static struct k_work_delayable bat_work;
static bool bat_low;
static bool led_on;

static inline uint16_t raw_to_vbat_mv(uint16_t raw)
{
	const uint32_t vbat_fs_mv =
		(uint32_t)((3600ULL * (BAT_DIVIDER_R1 + BAT_DIVIDER_R2)) / BAT_DIVIDER_R2);

	return (uint16_t)((((uint32_t)raw * vbat_fs_mv) + 2048U) >> 12);
}

static inline uint8_t vbat_mv_to_percent(uint16_t mv)
{
	if (mv <= BAT_MIN_MV) {
		return 0U;
	}
	if (mv >= BAT_MAX_MV) {
		return 100U;
	}
	return (uint8_t)(((uint32_t)(mv - BAT_MIN_MV) * 100U) /
			 (BAT_MAX_MV - BAT_MIN_MV));
}

static void bat_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	if (bat_low) {
		led_on = !led_on;
		if (led_on) {
			(void)debug_led_on(DEBUG_LED2);
		} else {
			(void)debug_led_off(DEBUG_LED2);
		}
		(void)k_work_reschedule(&bat_work, K_MSEC(BAT_BLINK_PERIOD_MS));
		return;
	}

	uint16_t raw = 0U;
	if (saadc_acq_read_bat(ad8232_dev, &raw) == 0) {
		uint16_t mv = raw_to_vbat_mv(raw);
		uint8_t pct = vbat_mv_to_percent(mv);

		printk("raw=%u, mv=%u, pct=%u%%\n",
		       (unsigned int)raw, (unsigned int)mv, (unsigned int)pct);

		if (pct < BAT_LOW_THRESHOLD) {
			bat_low = true;
			led_on = false;
			(void)debug_led_off(DEBUG_LED2);
		}
	}

	(void)k_work_reschedule(&bat_work,
				K_MSEC(bat_low ? BAT_BLINK_PERIOD_MS : BAT_CHECK_PERIOD_MS));
}

int battery_monitor_init(void)
{
	if (!device_is_ready(ad8232_dev)) {
		return -ENODEV;
	}

	uint16_t raw = 0U;
	if (saadc_acq_read_bat(ad8232_dev, &raw) == 0) {
		uint16_t mv = raw_to_vbat_mv(raw);
		uint8_t pct = vbat_mv_to_percent(mv);

		printk("raw=%u, mv=%u, pct=%u%%\n",
		       (unsigned int)raw, (unsigned int)mv, (unsigned int)pct);
		bat_low = (pct < BAT_LOW_THRESHOLD);
	}

	led_on = true;
	(void)debug_led_on(DEBUG_LED2);
	k_work_init_delayable(&bat_work, bat_work_handler);
	return 0;
}

void battery_monitor_start(void)
{
	(void)k_work_reschedule(&bat_work,
				K_MSEC(bat_low ? BAT_BLINK_PERIOD_MS : BAT_CHECK_PERIOD_MS));
}

static void run_stream_phase(int64_t duration_ms)
{
	if (ad8232_start(ad8232_dev) != 0) {
		return;
	}

	int64_t start = k_uptime_get();

	while ((k_uptime_get() - start) < duration_ms) {
		struct ad8232_buffer buf;

		if (ad8232_buffer_get(ad8232_dev, &buf, K_MSEC(500)) != 0) {
			break;
		}
		if (ad8232_buffer_release(ad8232_dev, &buf) != 0) {
			break;
		}
	}

	(void)ad8232_stop(ad8232_dev);
}

int main(void)
{
	(void)debug_io_init();
	k_msleep(3000);

	if (battery_monitor_init() != 0) {
		return -ENODEV;
	}
	battery_monitor_start();

	k_msleep(8000);
	while (1) {
		run_stream_phase(12000);
		k_msleep(8000);
	}

	return 0;
}
