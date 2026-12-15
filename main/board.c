#include "board.h"
#include "game_audio.h"
#include "video_format.h"
#include "ws154_pins.h"
#include "ws154_power.h"
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "board";
static i2c_master_bus_handle_t bus;
static bool audio_started, touch_on, rail_needed; /* rail_needed: the I2C bus failed without the codec rail */

static void output(gpio_num_t pin, int level)
{
    gpio_set_level(pin, level); /* preload before the pin becomes an output */
    const gpio_config_t config = {.pin_bit_mask = 1ULL << pin, .mode = GPIO_MODE_OUTPUT};
    gpio_config(&config);
    gpio_set_level(pin, level);
}

static board_wake_t wake_cause(void)
{
    const uint32_t causes = esp_sleep_get_wakeup_causes();
    if (causes & (1u << ESP_SLEEP_WAKEUP_EXT1)) {
        const uint64_t pins = esp_sleep_get_ext1_wakeup_status();
        const uint64_t both = (1ULL << WS154_BTN_BOOT) | (1ULL << WS154_BTN_PWR);
        if ((pins & both) == both) return WAKE_BOTH;
        if (pins & (1ULL << WS154_BTN_PWR)) return WAKE_PWR;
        if (pins & (1ULL << BOARD_TP_INT)) return WAKE_TOUCH;
        return WAKE_BOOT;
    }
    if (causes & (1u << ESP_SLEEP_WAKEUP_TIMER)) return WAKE_TIMER;
    return WAKE_COLD;
}

board_wake_t board_init(bool touch_power)
{
    const board_wake_t wake = wake_cause();
    esp_err_t error = ws154_power_latch_on(WS154_BATTERY_LATCH);
    if (error) ESP_LOGE(TAG, "battery latch: %s", esp_err_to_name(error));
    static const gpio_num_t wake_pins[] = {WS154_BTN_BOOT, WS154_BTN_PWR, BOARD_TP_INT};
    for (size_t i = 0; i < sizeof(wake_pins) / sizeof(wake_pins[0]); ++i) rtc_gpio_deinit(wake_pins[i]);
    /* The sound chip stays unpowered (rail high, active low) until a video with sound plays; the I2C bus
     * uses its own internal pull-ups meanwhile. board_i2c_trouble turns the rail on again if that is not enough. */
    output(WS154_AMP_ENABLE, 0);
    output(WS154_CODEC_RAIL, 1);
    output(BOARD_TP_RST, 1);
    gpio_hold_dis(WS154_AMP_ENABLE);
    gpio_hold_dis(WS154_CODEC_RAIL);
    gpio_hold_dis(BOARD_TP_RST);
    if (touch_power) board_touch_power(true);
    gpio_hold_dis(WS154_EPD_PWR);
    gpio_deep_sleep_hold_dis();
    const gpio_config_t inputs = {
        .pin_bit_mask = (1ULL << WS154_BTN_BOOT) | (1ULL << WS154_BTN_PWR) | (1ULL << BOARD_TP_INT),
        .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE};
    gpio_config(&inputs);
    const i2c_master_bus_config_t config = {
        .i2c_port = 0, .sda_io_num = WS154_I2C_SDA, .scl_io_num = WS154_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7, .flags.enable_internal_pullup = true,
    };
    error = i2c_new_master_bus(&config, &bus);
    if (error) ESP_LOGE(TAG, "I2C bus: %s", esp_err_to_name(error));
    ESP_LOGI(TAG, "BOARD_START,wake,%d", wake);
    return wake;
}

i2c_master_bus_handle_t board_i2c(void) { return bus; }

void board_touch_power(bool on)
{
    touch_on = on;
    output(WS154_EPD_PWR, on ? 0 : 1); /* active low */
}

bool board_touch_powered(void) { return touch_on; }

void board_i2c_trouble(void)
{
    if (rail_needed) return;
    rail_needed = true;
    output(WS154_CODEC_RAIL, 0);
    ESP_LOGW(TAG, "BOARD_RAIL_FALLBACK,the I2C bus needs the codec rail's pull-ups");
}

void board_audio_stop(void)
{
    if (audio_started) game_audio_shutdown();
    audio_started = false;
    output(WS154_AMP_ENABLE, 0);
    if (!rail_needed) output(WS154_CODEC_RAIL, 1);
}

esp_err_t board_audio_start(void)
{
    if (audio_started) return ESP_OK;
    /* Power the sound chip for as long as the video plays; board_audio_stop cuts it again. This code switches
     * the rail itself, so the audio component must not. */
    output(WS154_CODEC_RAIL, 0);
    vTaskDelay(pdMS_TO_TICKS(30));
    game_audio_config_t config = GAME_AUDIO_CONFIG_DEFAULT;
    config.rail = -1;
    esp_err_t error = game_audio_configure(&config);
    if (!error) error = game_audio_init(VIDEO_AUDIO_RATE);
    if (error) { ESP_LOGW(TAG, "AUDIO_UNAVAILABLE,error,%s", esp_err_to_name(error)); board_audio_stop(); }
    else audio_started = true;
    return error;
}

void board_deep_sleep(uint32_t timer_seconds, bool touch_wake)
{
    if (audio_started) game_audio_shutdown();
    audio_started = false;
    output(WS154_AMP_ENABLE, 0);
    output(WS154_CODEC_RAIL, 1);
    if (touch_wake) {
        /* The panel controller shares this supply; with no commands it leaves the picture alone. */
        board_touch_power(true);
        vTaskDelay(pdMS_TO_TICKS(300)); /* controller boot; its INT idles high afterwards */
        for (int i = 0; i < 100 && gpio_get_level(BOARD_TP_INT) == 0; ++i) vTaskDelay(pdMS_TO_TICKS(20));
        if (gpio_get_level(BOARD_TP_INT) == 0) {
            ESP_LOGW(TAG, "touch INT stuck low, sleeping without touch wake");
            touch_wake = false;
        }
    }
    if (!touch_wake) board_touch_power(false);
    ws154_power_wait_released(WS154_BTN_BOOT);
    ws154_power_wait_released(WS154_BTN_PWR);
    static const gpio_num_t held[] = {WS154_BATTERY_LATCH, WS154_EPD_PWR, WS154_CODEC_RAIL, WS154_AMP_ENABLE, BOARD_TP_RST};
    esp_err_t error = ws154_power_hold_for_deep_sleep(held, sizeof(held) / sizeof(held[0]));
    if (error) ESP_LOGE(TAG, "sleep holds: %s", esp_err_to_name(error));
    uint64_t mask = (1ULL << WS154_BTN_BOOT) | (1ULL << WS154_BTN_PWR);
    if (touch_wake) mask |= 1ULL << BOARD_TP_INT;
    esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON); /* keeps the RTC pull-ups on */
    for (gpio_num_t pin = 0; pin < GPIO_NUM_MAX; ++pin) {
        if (!(mask & (1ULL << pin))) continue;
        rtc_gpio_init(pin);
        rtc_gpio_set_direction(pin, RTC_GPIO_MODE_INPUT_ONLY);
        rtc_gpio_pulldown_dis(pin);
        rtc_gpio_pullup_en(pin);
    }
    error = esp_sleep_enable_ext1_wakeup_io(mask, ESP_EXT1_WAKEUP_ANY_LOW);
    if (error) ESP_LOGE(TAG, "ext1 wake: %s", esp_err_to_name(error));
    if (timer_seconds) esp_sleep_enable_timer_wakeup((uint64_t)timer_seconds * 1000000ULL);
    ESP_LOGI(TAG, "BOARD_SLEEP,timer_s,%u,touch_wake,%d", (unsigned)timer_seconds, touch_wake);
    esp_deep_sleep_start();
}

bool board_power_off(void)
{
    if (audio_started) game_audio_shutdown();
    audio_started = false;
    output(WS154_AMP_ENABLE, 0);
    output(WS154_CODEC_RAIL, 1);
    board_touch_power(false);
    /* Both buttons up: PWR held would keep the battery connected, BOOT would have nothing to do with it. */
    ws154_power_wait_released(WS154_BTN_BOOT);
    ws154_power_wait_released(WS154_BTN_PWR);
    ESP_LOGI(TAG, "BOARD_POWER_OFF");
    gpio_hold_dis(WS154_BATTERY_LATCH);
    gpio_set_level(WS154_BATTERY_LATCH, 0);
    vTaskDelay(pdMS_TO_TICKS(2000));
    /* Still running: USB is powering the board. */
    ESP_LOGW(TAG, "BOARD_POWER_OFF_FAILED,still powered");
    ws154_power_latch_on(WS154_BATTERY_LATCH);
    output(WS154_CODEC_RAIL, 0);
    return false;
}
