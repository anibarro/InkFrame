#include "touch.h"
#include "board.h"
#include "input.h"
#include "sdkconfig.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdlib.h>

static const char *TAG = "touch";
static i2c_master_dev_handle_t device;

#define POLL_MS 20
#define SWIPE_PX 40
#define STILL_PX 16
#define HOLD_US 700000

#ifndef CONFIG_INKFRAME_TOUCH_SWAP_XY
#define CONFIG_INKFRAME_TOUCH_SWAP_XY 0
#endif
#ifndef CONFIG_INKFRAME_TOUCH_MIRROR_X
#define CONFIG_INKFRAME_TOUCH_MIRROR_X 0
#endif
#ifndef CONFIG_INKFRAME_TOUCH_MIRROR_Y
#define CONFIG_INKFRAME_TOUCH_MIRROR_Y 0
#endif

/* One contact: true and panel coordinates while a finger is down. */
static bool read_point(int *x, int *y, bool *ok)
{
    uint8_t reg = 0x02, data[5];
    *ok = i2c_master_transmit_receive(device, &reg, 1, data, sizeof(data), 30) == ESP_OK;
    if (!*ok || (data[0] & 0x0f) == 0) return false;
    int px = ((data[1] & 0x0f) << 8) | data[2], py = ((data[3] & 0x0f) << 8) | data[4];
    if (CONFIG_INKFRAME_TOUCH_SWAP_XY) { const int t = px; px = py; py = t; }
    if (CONFIG_INKFRAME_TOUCH_MIRROR_X) px = 199 - px;
    if (CONFIG_INKFRAME_TOUCH_MIRROR_Y) py = 199 - py;
    *x = px < 0 ? 0 : px > 199 ? 199 : px;
    *y = py < 0 ? 0 : py > 199 ? 199 : py;
    return true;
}

static void touch_task(void *unused)
{
    (void)unused;
    bool down = false, held = false;
    int x0 = 0, y0 = 0, x = 0, y = 0;
    int64_t since = 0, quiet_until = 0;
    int failures = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
        const int64_t now = esp_timer_get_time();
        /* The FT6336 only pulses INT briefly with each new report (polling mode), so sampling the pin every
         * 20 ms misses almost every touch. Reading the five touch bytes costs under a millisecond: poll them. */
        if (!board_touch_powered() || now < quiet_until) { down = false; continue; }
        bool ok;
        int px, py;
        const bool contact = read_point(&px, &py, &ok);
        if (!ok) {
            down = false; quiet_until = now + 500000; /* still booting after power-up */
            if (++failures == 6) board_i2c_trouble(); /* never answers: perhaps the bus needs the codec rail's pull-ups */
            continue;
        }
        failures = 0;
        if (contact) {
            input_touch_activity();
            if (!down) { down = true; held = false; x0 = x = px; y0 = y = py; since = now; continue; }
            x = px; y = py;
            if (!held && abs(x - x0) < STILL_PX && abs(y - y0) < STILL_PX && now - since >= HOLD_US) {
                held = true;
                input_post(&(input_event_t){.type = IN_TOUCH_HOLD, .x = (int16_t)x0, .y = (int16_t)y0});
            }
            continue;
        }
        if (!down) continue;
        down = false;
        if (held) continue;
        const int dx = x - x0, dy = y - y0;
        input_event_t event = {.type = IN_TAP, .x = (int16_t)x0, .y = (int16_t)y0};
        if (abs(dx) >= SWIPE_PX || abs(dy) >= SWIPE_PX) {
            if (abs(dx) >= abs(dy)) event.type = dx < 0 ? IN_SWIPE_LEFT : IN_SWIPE_RIGHT;
            else event.type = dy < 0 ? IN_SWIPE_UP : IN_SWIPE_DOWN;
        }
        ESP_LOGI(TAG, "TOUCH,type,%d,x0,%d,y0,%d,x1,%d,y1,%d", event.type, x0, y0, x, y);
        input_post(&event);
    }
}

esp_err_t touch_start(void)
{
    if (!board_i2c()) return ESP_ERR_INVALID_STATE;
    const i2c_device_config_t config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = BOARD_TOUCH_ADDR, .scl_speed_hz = 100000,
    };
    esp_err_t error = i2c_master_bus_add_device(board_i2c(), &config, &device);
    if (error) return error;
    /* A powered-off controller NACKs; that is expected and handled, not worth a log line each time. */
    esp_log_level_set("i2c.master", ESP_LOG_NONE);
    return xTaskCreate(touch_task, "touch", 3072, NULL, 5, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
