#ifndef HW_H
#define HW_H

#include <stdbool.h>

/* GPIOs from the devicetree zephyr,user node. Lid and presence changes are
 * debounced and posted as EVT_LID_* / EVT_DEVICE_*. */
int hw_init(void);

bool lid_is_closed(void);
bool device_is_present(void);
void uv_set(bool on);
void charge_power_set(bool on);

#endif
