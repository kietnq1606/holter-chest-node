#ifndef LEAD_MONITOR_H_
#define LEAD_MONITOR_H_

#include <stdbool.h>

/* Call from system_init() after debug_io_init() and battery_monitor_init(). */
int lead_monitor_init(void);

/* Call from system_run() to start periodic LO+/LO- polling and LED alert. */
void lead_monitor_start(void);

/* Lock-free status: true when both electrodes are stably attached. */
bool lead_monitor_is_ok(void);

#endif /* LEAD_MONITOR_H_ */
