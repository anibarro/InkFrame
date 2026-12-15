/* Runs in RTC memory right as the chip wakes from deep sleep, before the bootloader and the app (which
 * take a few hundred milliseconds). Pressing both buttons to open the menu is usually a quick click
 * that is over by the time the app starts, so the stub watches the buttons while they are still down.
 * Files named rtc_wake_stub* are placed in RTC memory by the linker; only ROM functions are called. */
#include "esp_rom_sys.h"
#include "esp_sleep.h"
#include "soc/rtc_io_reg.h"
#include "soc/soc.h"
#include "ws154_pins.h"
#include <stdbool.h>
#include <stdint.h>

/* 1: BOOT and PWR were down together right after the wake. Read by app_main. */
uint32_t inkframe_wake_both;

void esp_wake_deep_sleep(void)
{
    esp_default_wake_deep_sleep();
    inkframe_wake_both = 0;
    /* While the board sleeps the buttons are RTC inputs (RTC GPIO n = GPIO n on the S3). Watch for up
     * to 300 ms for the second button; stop as soon as both are up. */
    for (int ms = 0; ms < 300; ++ms) {
        const uint32_t in = REG_GET_FIELD(RTC_GPIO_IN_REG, RTC_GPIO_IN_NEXT);
        const bool boot = !(in & (1u << WS154_BTN_BOOT)), pwr = !(in & (1u << WS154_BTN_PWR));
        if (boot && pwr) { inkframe_wake_both = 1; return; }
        if (!boot && !pwr) return;
        esp_rom_delay_us(1000);
    }
}
