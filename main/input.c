#include "input.h"
#include "ws154_pins.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include <stdatomic.h>

#define DEBOUNCE_US 30000
#define HOLD_US 700000
#define REPEAT_US 250000

typedef struct {
    bool raw, stable, handled;
    int64_t changed, pressed, next_repeat;
} button_t;

static QueueHandle_t queue;
static button_t buttons[2];
static bool chord;
static _Atomic int64_t activity;

void input_post(const input_event_t *event)
{
    atomic_store(&activity, esp_timer_get_time());
    if (queue) xQueueSend(queue, event, 0);
}

static void post(input_type_t type, bool repeat)
{
    const input_event_t event = {.type = type, .repeat = repeat};
    input_post(&event);
}

static void sample(void)
{
    const int64_t now = esp_timer_get_time();
    const bool down[2] = {gpio_get_level(WS154_BTN_BOOT) == 0, gpio_get_level(WS154_BTN_PWR) == 0};
    for (unsigned i = 0; i < 2; ++i) {
        button_t *b = &buttons[i];
        if (down[i] != b->raw) { b->raw = down[i]; b->changed = now; }
        if (now - b->changed < DEBOUNCE_US || b->stable == b->raw) continue;
        b->stable = b->raw;
        atomic_store(&activity, now);
        if (b->stable) {
            b->pressed = now; b->handled = false; b->next_repeat = 0;
            if (buttons[!i].stable && !chord) {
                /* Second button of a pair: one event for both, nothing more until both are up. */
                chord = true;
                post(IN_BOTH, false);
            }
        } else if (!b->handled && !chord) {
            post(i ? IN_PWR : IN_BOOT, false);
        }
        if (chord) buttons[0].handled = buttons[1].handled = true;
    }
    for (unsigned i = 0; i < 2; ++i) {
        button_t *b = &buttons[i];
        if (!b->stable || chord) continue;
        if (!b->handled && now - b->pressed >= HOLD_US) {
            b->handled = true; b->next_repeat = now + REPEAT_US;
            post(i ? IN_PWR_HOLD : IN_BOOT_HOLD, false);
        } else if (b->handled && b->next_repeat && now >= b->next_repeat) {
            b->next_repeat = now + REPEAT_US;
            post(i ? IN_PWR_HOLD : IN_BOOT_HOLD, true);
        }
    }
    if (!buttons[0].stable && !buttons[1].stable) chord = false;
}

static void button_task(void *unused)
{
    (void)unused;
    for (;;) { sample(); vTaskDelay(pdMS_TO_TICKS(10)); }
}

esp_err_t input_start(void)
{
    queue = xQueueCreate(16, sizeof(input_event_t));
    if (!queue) return ESP_ERR_NO_MEM;
    const int64_t now = esp_timer_get_time();
    for (unsigned i = 0; i < 2; ++i) {
        const bool down = gpio_get_level(i ? WS154_BTN_PWR : WS154_BTN_BOOT) == 0;
        buttons[i] = (button_t){.raw = down, .stable = down, .handled = true, .changed = now, .pressed = now};
    }
    atomic_store(&activity, now);
    return xTaskCreate(button_task, "buttons", 2560, NULL, 6, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

bool input_wait(input_event_t *event, int32_t timeout_ms)
{
    const TickType_t ticks = timeout_ms < 0 ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    return xQueueReceive(queue, event, ticks) == pdTRUE;
}

void input_flush(void) { xQueueReset(queue); }
bool input_pending(void) { return queue && uxQueueMessagesWaiting(queue) > 0; }

void input_wait_release(void)
{
    while (gpio_get_level(WS154_BTN_BOOT) == 0 || gpio_get_level(WS154_BTN_PWR) == 0) vTaskDelay(pdMS_TO_TICKS(20));
    vTaskDelay(pdMS_TO_TICKS(60));
    input_flush();
}

int64_t input_last_activity(void) { return atomic_load(&activity); }
void input_touch_activity(void) { atomic_store(&activity, esp_timer_get_time()); }
