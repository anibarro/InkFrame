#include "clock.h"
#include "board.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <sys/time.h>

/* PCF85063: Control_1 (0x00) bit 5 is STOP; 0x04..0x0A hold BCD seconds (bit 7 set: the oscillator
 * stopped and the time is lost), minutes, hours, day, weekday, month and year. */
#define RTC_ADDRESS 0x51
#define REG_CONTROL_1 0x00
#define REG_SECONDS 0x04
#define CONTROL_STOP 0x20
#define CONTROL_12H 0x02
#define SECONDS_OS 0x80
/* Anything before 2024 cannot be a time somebody set. */
#define PLAUSIBLE_YEAR 2024

static const char *TAG = "clock";
static i2c_master_dev_handle_t rtc;
static bool valid;

static unsigned from_bcd(uint8_t v) { return (v >> 4) * 10u + (v & 15u); }
static uint8_t to_bcd(unsigned v) { return (uint8_t)(((v / 10u) << 4) | (v % 10u)); }
static bool bcd_ok(uint8_t v, unsigned max) { return (v & 15u) < 10u && from_bcd(v) <= max; }

int clock_days_in_month(int year, int month)
{
    static const int days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    return days[(month - 1) % 12] + (month == 2 && leap);
}

static void set_system(const struct tm *when)
{
    struct tm copy = *when;
    const struct timeval now = {.tv_sec = mktime(&copy)}; /* no TZ is set, so this is the wall-clock time */
    settimeofday(&now, NULL);
}

void clock_init(void)
{
    i2c_master_bus_handle_t bus = board_i2c();
    if (!bus) return;
    const i2c_device_config_t config = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = RTC_ADDRESS, .scl_speed_hz = 100000};
    if (i2c_master_bus_add_device(bus, &config, &rtc)) { rtc = NULL; return; }
    uint8_t reg = REG_CONTROL_1, control = 0, t[7] = {0};
    esp_err_t error = i2c_master_transmit_receive(rtc, &reg, 1, &control, 1, 100);
    reg = REG_SECONDS;
    if (!error) error = i2c_master_transmit_receive(rtc, &reg, 1, t, 7, 100);
    if (error) {
        /* No answer with the codec rail off: the bus may need the rail's pull-ups. */
        board_i2c_trouble();
        vTaskDelay(pdMS_TO_TICKS(30));
        reg = REG_CONTROL_1;
        error = i2c_master_transmit_receive(rtc, &reg, 1, &control, 1, 100);
        reg = REG_SECONDS;
        if (!error) error = i2c_master_transmit_receive(rtc, &reg, 1, t, 7, 100);
    }
    if (error) { ESP_LOGW(TAG, "CLOCK_RTC_ABSENT,%s", esp_err_to_name(error)); return; }
    const bool hours_ok = (control & CONTROL_12H) ? false : bcd_ok(t[2] & 0x3f, 23);
    if ((t[0] & SECONDS_OS) || (control & CONTROL_STOP) || !bcd_ok(t[0] & 0x7f, 59) || !bcd_ok(t[1] & 0x7f, 59) || !hours_ok ||
        !bcd_ok(t[3] & 0x3f, 31) || !bcd_ok(t[5] & 0x1f, 12) || !bcd_ok(t[6], 99) || !(t[3] & 0x3f) || !(t[5] & 0x1f)) {
        ESP_LOGW(TAG, "CLOCK_RTC_LOST,control,0x%02x,seconds,0x%02x", control, t[0]);
        return;
    }
    struct tm now = {.tm_sec = (int)from_bcd(t[0] & 0x7f), .tm_min = (int)from_bcd(t[1] & 0x7f), .tm_hour = (int)from_bcd(t[2] & 0x3f),
                     .tm_mday = (int)from_bcd(t[3] & 0x3f), .tm_mon = (int)from_bcd(t[5] & 0x1f) - 1, .tm_year = 100 + (int)from_bcd(t[6])};
    if (now.tm_year + 1900 < PLAUSIBLE_YEAR) { ESP_LOGW(TAG, "CLOCK_RTC_IMPLAUSIBLE,%d", now.tm_year + 1900); return; }
    set_system(&now);
    valid = true;
    ESP_LOGI(TAG, "CLOCK_RTC,%04d-%02d-%02d %02d:%02d:%02d", now.tm_year + 1900, now.tm_mon + 1, now.tm_mday, now.tm_hour, now.tm_min, now.tm_sec);
}

bool clock_get(struct tm *now)
{
    if (!valid) return false;
    const time_t seconds = time(NULL);
    gmtime_r(&seconds, now); /* the wall-clock time, as stored */
    return true;
}

bool clock_set(const struct tm *when)
{
    if (!rtc) return false;
    struct tm t = *when;
    t.tm_sec = 0;
    time_t seconds = mktime(&t);
    gmtime_r(&seconds, &t); /* normalised, with the weekday */
    const uint8_t start[2] = {REG_CONTROL_1, 0}; /* running, 24-hour mode */
    const uint8_t regs[8] = {REG_SECONDS, to_bcd((unsigned)t.tm_sec), to_bcd((unsigned)t.tm_min), to_bcd((unsigned)t.tm_hour),
                             to_bcd((unsigned)t.tm_mday), (uint8_t)t.tm_wday, to_bcd((unsigned)t.tm_mon + 1u), to_bcd((unsigned)(t.tm_year % 100))};
    esp_err_t error = i2c_master_transmit(rtc, start, sizeof(start), 100);
    if (!error) error = i2c_master_transmit(rtc, regs, sizeof(regs), 100);
    if (error) { ESP_LOGW(TAG, "CLOCK_SET_FAILED,%s", esp_err_to_name(error)); return false; }
    set_system(&t);
    valid = true;
    ESP_LOGI(TAG, "CLOCK_SET,%04d-%02d-%02d %02d:%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min);
    return true;
}
