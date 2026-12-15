#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "driver/i2c_master.h"
#include "esp_err.h"

/* Touch variant of the board: FT6336 on the shared I2C bus, powered from the switched panel supply. */
#define BOARD_TP_RST 7
#define BOARD_TP_INT 21
#define BOARD_TOUCH_ADDR 0x38

/* WAKE_BOTH: BOOT and PWR were both down when the chip woke (the shortcut to the menu). */
typedef enum { WAKE_COLD, WAKE_TIMER, WAKE_BOOT, WAKE_PWR, WAKE_TOUCH, WAKE_BOTH } board_wake_t;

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
/* Shuts the sound chip down and cuts its power again (unless the I2C bus needed the rail). */
void board_audio_stop(void);
/* The I2C devices did not answer with the codec rail off: powers the rail (and its pull-ups) for this wake. */
void board_i2c_trouble(void);

/* Deep sleep with the panel already closed and the card unmounted. Wakes on BOOT or PWR, on touch if
 * touch_wake, and after timer_seconds if nonzero. Does not return. */
void board_deep_sleep(uint32_t timer_seconds, bool touch_wake) __attribute__((noreturn));

/* A real power-off: releases the battery latch so the battery is disconnected once the PWR button is up; the
 * panel keeps its picture without power. Pressing PWR turns the board on again. Returns only if the board is
 * still powered afterwards (USB power, which the latch cannot cut), with everything as before. */
bool board_power_off(void);
