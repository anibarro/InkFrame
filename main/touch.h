#pragma once
#include "esp_err.h"

/* FT6336 polling task: turns finger contacts into IN_TAP, IN_TOUCH_HOLD and IN_SWIPE_* events.
 * Reads nothing while the touch supply is off. */
esp_err_t touch_start(void);
