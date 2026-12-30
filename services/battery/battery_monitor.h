#ifndef BATTERY_MONITOR_H_
#define BATTERY_MONITOR_H_

#include <stdbool.h>

/* Call from system_init() after debug_io_init() and before starting threads. */
int battery_monitor_init(void);

/* Call from system_run() to start periodic battery check and LED indicator. */
void battery_monitor_start(void);

/* Temporarily yield DEBUG_LED2 to higher-priority alerts, restoring it on false. */
void battery_monitor_set_led_override(bool override);

#endif /* BATTERY_MONITOR_H_ */
