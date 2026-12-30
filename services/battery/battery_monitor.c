#include "battery_monitor.h"
#include "debug_io.h"
#include "saadc_acq.h"
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>

#define BAT_DIVIDER_R1       10U
#define BAT_DIVIDER_R2       10U

#define BAT_MAX_MV           4200U
#define BAT_MIN_MV           3000U
#define BAT_LOW_THRESHOLD    40U

#define BAT_CHECK_PERIOD_MS  10000U
#define BAT_BLINK_PERIOD_MS  1000U

static const struct device *const ad8232_dev = DEVICE_DT_GET(DT_NODELABEL(ad8232));
static struct k_work_delayable bat_work;
static bool bat_low;
static bool led_on;
static bool led_override;

static inline uint8_t get_bat_percent(uint16_t raw)
{
	/* SAADC 12-bit full-scale is 3600 mV (0.6 V internal ref / (1/6) gain). */
	const uint32_t vbat_fs_mv =
		(uint32_t)((3600ULL * (BAT_DIVIDER_R1 + BAT_DIVIDER_R2)) / BAT_DIVIDER_R2);
	uint16_t vbat_mv = (uint16_t)((((uint32_t)raw * vbat_fs_mv) + 2048U) >> 12);

	if (vbat_mv <= BAT_MIN_MV) {
		return 0U;
	}
	if (vbat_mv >= BAT_MAX_MV) {
		return 100U;
	}
	return (uint8_t)(((uint32_t)(vbat_mv - BAT_MIN_MV) * 100U) /
			 (BAT_MAX_MV - BAT_MIN_MV));
}

static void bat_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	/* Once latched low, keep blinking until power-off. */
	if (bat_low) {
		led_on = !led_on;
		if (!led_override) {
			if (led_on) {
				(void)debug_led_on(DEBUG_LED2);
			} else {
				(void)debug_led_off(DEBUG_LED2);
			}
		}
		(void)k_work_reschedule(&bat_work, K_MSEC(BAT_BLINK_PERIOD_MS));
		return;
	}

	uint16_t raw = 0U;
	if (saadc_acq_read_bat(ad8232_dev, &raw) == 0 &&
	    get_bat_percent(raw) < BAT_LOW_THRESHOLD) {
		bat_low = true;
		led_on = false;
		if (!led_override) {
			(void)debug_led_off(DEBUG_LED2);
		}
		(void)k_work_reschedule(&bat_work, K_MSEC(BAT_BLINK_PERIOD_MS));
		return;
	}

	(void)k_work_reschedule(&bat_work, K_MSEC(BAT_CHECK_PERIOD_MS));
}

int battery_monitor_init(void)
{
	if (!device_is_ready(ad8232_dev)) {
		return -ENODEV;
	}

	uint16_t raw = 0U;
	if (saadc_acq_read_bat(ad8232_dev, &raw) == 0 &&
	    get_bat_percent(raw) < BAT_LOW_THRESHOLD) {
		bat_low = true;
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

void battery_monitor_set_led_override(bool override)
{
	led_override = override;
	if (!override) {
		if (led_on) {
			(void)debug_led_on(DEBUG_LED2);
		} else {
			(void)debug_led_off(DEBUG_LED2);
		}
	}
}
