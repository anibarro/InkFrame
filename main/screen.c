#include "screen.h"
#include "board.h"
#include "draw.h"
#include "epd_present.h"
#include "fast_display.h"
#include "esp_attr.h"
#include "esp_timer.h"
#include <stdatomic.h>

static DMA_ATTR uint8_t panel[SSD1681_FRAME_BYTES];
static _Atomic bool failed;
static display_mode_t mode = DISPLAY_STANDARD;

static epd_present_mode_t present_mode(void)
{
    return (epd_present_mode_t){.mode = mode, .dither_black = DITHER_PULSES_DEFAULT, .dither_white = DITHER_PULSES_DEFAULT};
}

static void on_fail(void) { atomic_store(&failed, true); }

static epd_present_t presenter = {.config = {.frame = panel, .mode = present_mode, .on_fail = on_fail, .log_tag = "screen"}};

uint8_t *screen_frame(void) { return panel; }
void screen_set_mode(display_mode_t m) { mode = m; }
display_mode_t screen_mode(void) { return mode; }
void screen_set_gray(const uint8_t *packed, game_view_t view) { epd_present_set_gray_view(&presenter, packed, view); }
bool screen_failed(void) { return atomic_load(&failed); }
void screen_fail(void) { atomic_store(&failed, true); }

static bool settle(void)
{
    /* Grays take several drive passes after the full refresh; finish them before anything else. */
    while (epd_present_pending(&presenter) || presenter.settling) {
        const int state = epd_present_service(&presenter);
        if (state < 0) return false;
        if (state == 0) break;
    }
    return !screen_failed();
}

bool screen_show(void)
{
    if (mode != DISPLAY_GRAYSCALE) epd_present_set_gray_view(&presenter, NULL, GAME_VIEW_CLASSIC);
    if (!epd_present(&presenter, true)) return false;
    return mode == DISPLAY_GRAYSCALE ? settle() : true;
}

bool screen_show_clean(void)
{
    if (mode != DISPLAY_GRAYSCALE) epd_present_set_gray_view(&presenter, NULL, GAME_VIEW_CLASSIC);
    if (!presenter.display) {
        /* Opening the panel is itself a full refresh. */
        if (!epd_present(&presenter, true)) return false;
    } else if (epd_present_clean(&presenter)) {
        epd_present_close(&presenter);
        screen_fail();
        return false;
    }
    return settle();
}

int64_t screen_service(void)
{
    if (!presenter.display) return INT64_MAX;
    if (epd_present_service(&presenter) < 0) return INT64_MAX;
    return epd_present_service_deadline(&presenter);
}

bool screen_close(void)
{
    const bool ok = epd_present_close(&presenter);
    /* Closing cuts the panel supply, and the touch controller with it: keep touch alive while awake. */
    board_touch_power(true);
    return ok;
}

bool screen_message(const char *title, const char *line1, const char *line2, const char *footer)
{
    screen_set_mode(DISPLAY_STANDARD);
    draw_fill(panel, false);
    draw_text_centered(panel, 50, title, 2, true);
    draw_text_centered(panel, 92, line1, 1, true);
    draw_text_centered(panel, 110, line2, 1, true);
    draw_text_centered(panel, 180, footer, 1, true);
    return screen_show();
}

esp_err_t screen_full_refresh(ssd1681_handle_t d) { return epd_present_full_refresh(&presenter, d); }
unsigned screen_partial_activations(void) { return epd_present_partial_activations(&presenter); }
bool screen_take_display(ssd1681_handle_t display, unsigned updates, bool analog)
{
    return epd_present_take(&presenter, display, updates, analog);
}
