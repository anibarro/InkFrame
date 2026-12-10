#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "driver/i2c_master.h"
#include "esp_err.h"

/* Touch variant of the board: FT6336 on the shared I2C bus, powered from the switched panel supply. */
#define BOARD_TP_RST 7
#define BOARD_TP_INT 21
#define BOARD_TOUCH_ADDR 0x38

typedef enum { WAKE_COLD, WAKE_TIMER, WAKE_BOOT, WAKE_PWR, WAKE_TOUCH } board_wake_t;

/* Battery latch, releases the deep-sleep holds, codec rail (it also powers the I2C pull-ups), the
 * I2C bus and the touch supply. Returns why the chip started. */
board_wake_t board_init(bool touch_power);
i2c_master_bus_handle_t board_i2c(void);

/* The touch controller shares the panel supply. The display driver cuts it whenever it closes the
 * panel; this drives it on again while the panel is closed. No effect while the driver owns it. */
void board_touch_power(bool on);
bool board_touch_powered(void);

/* Sound on first use: the codec start takes a few hundred milliseconds that a photo wake should not pay. */
esp_err_t board_audio_start(void);

/* Deep sleep with the panel already closed and the card unmounted. Wakes on BOOT or PWR, on touch if
 * touch_wake, and after timer_seconds if nonzero. Does not return. */
void board_deep_sleep(uint32_t timer_seconds, bool touch_wake) __attribute__((noreturn));
