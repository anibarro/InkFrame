#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

typedef enum {
    IN_NONE,
    IN_BOOT,        /* BOOT pressed and released */
    IN_PWR,         /* PWR pressed and released */
    IN_BOOT_HOLD,   /* BOOT held 0.7 s, then again every 0.25 s while held (repeat set) */
    IN_PWR_HOLD,
    IN_BOTH,        /* both buttons down together */
    IN_TAP,         /* x, y: where on the panel */
    IN_TOUCH_HOLD,  /* finger kept still for 0.7 s */
    IN_SWIPE_LEFT, IN_SWIPE_RIGHT, IN_SWIPE_UP, IN_SWIPE_DOWN,
} input_type_t;

typedef struct {
    input_type_t type;
    int16_t x, y;
    bool repeat;
} input_event_t;

/* Buttons already down at start (the press that woke the board) give no event until released. */
esp_err_t input_start(void);
/* Waits up to timeout_ms (negative: forever); false on timeout. */
bool input_wait(input_event_t *event, int32_t timeout_ms);
void input_post(const input_event_t *event);
void input_flush(void);
/* True if events are already waiting: a screen about to be drawn may be out of date. */
bool input_pending(void);
/* Waits until both buttons are up, then drops queued events. */
void input_wait_release(void);
/* esp_timer time of the last button or touch activity. */
int64_t input_last_activity(void);
void input_touch_activity(void);
