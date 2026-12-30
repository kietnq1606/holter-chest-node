#include "lead_monitor.h"
#include "battery_monitor.h"
#include "debug_io.h"
#include "saadc_acq.h"
#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>

#define LEAD_POLL_PERIOD_MS   100U
#define LEAD_ON_DEBOUNCE_CNT  10U /* 1.0 s stable attach before starting */
#define LEAD_OFF_DEBOUNCE_CNT 15U /* 1.5 s continuous detach before pausing */
#define LEAD_BLINK_DIVIDER    3U  /* 300 ms 3-LED blink period */
#define LEAD_LOG_DIVIDER      10U /* Print LO+/LO- status every 1.0 s while waiting */

static const struct device *const ad8232_dev = DEVICE_DT_GET(DT_NODELABEL(ad8232));
static struct k_work_delayable lead_work;
static atomic_t lead_ok;
static uint8_t stable_cnt;
static uint8_t blink_tick;
static uint8_t log_tick;
static bool blink_on;

static void set_all_leds(bool on)
{
	if (on) {
		(void)debug_led_on(DEBUG_LED1);
		(void)debug_led_on(DEBUG_LED2);
		(void)debug_led_on(DEBUG_LED3);
	} else {
		(void)debug_led_off(DEBUG_LED1);
		(void)debug_led_off(DEBUG_LED2);
		(void)debug_led_off(DEBUG_LED3);
	}
}

static void lead_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	bool lo_p = true;
	bool lo_m = true;
	bool attached = (ad8232_get_lo_plus(ad8232_dev, &lo_p) == 0 &&
			 ad8232_get_lo_minus(ad8232_dev, &lo_m) == 0 &&
			 !lo_p && !lo_m);

	if (atomic_get(&lead_ok) == 0) {
		if (attached) {
			if (++stable_cnt >= LEAD_ON_DEBOUNCE_CNT) {
				stable_cnt = 0U;
				log_tick = 0U;
				atomic_set(&lead_ok, 1);
				(void)debug_led_off(DEBUG_LED1);
				(void)debug_led_off(DEBUG_LED3);
				battery_monitor_set_led_override(false);
				printk("LeadMonitor: electrodes attached (LO+=%d LO-=%d)\n",
				       (int)lo_p, (int)lo_m);
			}
		} else if (stable_cnt > 0U) {
			stable_cnt--;
		}

		if (atomic_get(&lead_ok) == 0) {
			if (++blink_tick >= LEAD_BLINK_DIVIDER) {
				blink_tick = 0U;
				blink_on = !blink_on;
				set_all_leds(blink_on);
			}
			if (++log_tick >= LEAD_LOG_DIVIDER) {
				log_tick = 0U;
				printk("LeadMonitor: waiting (LO+=%d LO-=%d)\n",
				       (int)lo_p, (int)lo_m);
			}
		}
	} else {
		if (!attached) {
			if (++stable_cnt >= LEAD_OFF_DEBOUNCE_CNT) {
				stable_cnt = 0U;
				log_tick = 0U;
				atomic_set(&lead_ok, 0);
				battery_monitor_set_led_override(true);
				blink_tick = 0U;
				blink_on = true;
				set_all_leds(true);
				printk("LeadMonitor: electrode detached (LO+=%d LO-=%d)\n",
				       (int)lo_p, (int)lo_m);
			}
		} else if (stable_cnt > 0U) {
			stable_cnt--;
		}
	}

	(void)k_work_reschedule(&lead_work, K_MSEC(LEAD_POLL_PERIOD_MS));
}

int lead_monitor_init(void)
{
	if (!device_is_ready(ad8232_dev)) {
		return -ENODEV;
	}

	atomic_set(&lead_ok, 0);
	stable_cnt = 0U;
	blink_tick = 0U;
	log_tick = LEAD_LOG_DIVIDER;
	blink_on = false;
	battery_monitor_set_led_override(true);
	k_work_init_delayable(&lead_work, lead_work_handler);
	return 0;
}

void lead_monitor_start(void)
{
	(void)k_work_reschedule(&lead_work, K_NO_WAIT);
}

bool lead_monitor_is_ok(void)
{
	return atomic_get(&lead_ok) != 0;
}
