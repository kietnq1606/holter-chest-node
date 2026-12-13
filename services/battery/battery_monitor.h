#ifndef BATTERY_MONITOR_H_
#define BATTERY_MONITOR_H_

/* Call from system_init() after debug_io_init() and before starting threads. */
int battery_monitor_init(void);

/* Call from system_run() to start periodic battery check and LED indicator. */
void battery_monitor_start(void);

#endif /* BATTERY_MONITOR_H_ */
