#include "ui.h"
#include "draw.h"
#include "screen.h"
#include "esp_timer.h"
#include <stdio.h>

#define TITLE_H 24

bool ui_wait(input_event_t *event, int64_t until)
{
    for (;;) {
        const int64_t now = esp_timer_get_time();
        if (until != INT64_MAX && now >= until) return false;
        int64_t next = screen_service();
        if (screen_failed()) return false;
        if (next > until) next = until;
        int64_t wait_ms = next == INT64_MAX ? -1 : (next - now + 999) / 1000;
        if (wait_ms > 1000 || wait_ms < 0) wait_ms = 1000; /* stay responsive to the deadline */
        if (input_wait(event, (int32_t)wait_ms)) return true;
    }
}

static void draw_menu(const char *title, const char *const *items, unsigned count, unsigned selected,
                      unsigned first, unsigned rows, unsigned scale, unsigned row_h)
{
    uint8_t *f = screen_frame();
    draw_fill(f, false);
    draw_rect(f, 0, 0, DRAW_SIZE, TITLE_H, true);
    char text[40];
    draw_fit(text, sizeof(text), title, 15);
    draw_text_centered(f, 5, text, 2, false);
    const unsigned chars = (DRAW_SIZE - 12) / (6 * scale);
    for (unsigned r = 0; r < rows && first + r < count; ++r) {
        const unsigned i = first + r;
        const int y = TITLE_H + 4 + (int)(r * row_h);
        const bool on = i == selected;
        if (on) draw_rect(f, 0, y, DRAW_SIZE - 6, (int)row_h, true);
        draw_fit(text, sizeof(text), items[i], chars);
        draw_text(f, 4, y + (int)(row_h - 7 * scale) / 2, text, scale, !on);
    }
    if (count > rows) {
        /* Scroll bar on the right edge. */
        const int top = TITLE_H + 4, height = (int)(rows * row_h);
        const int bar = height * (int)rows / (int)count < 8 ? 8 : height * (int)rows / (int)count;
        const int y = top + (height - bar) * (int)first / (int)(count - rows);
        draw_rect(f, DRAW_SIZE - 3, top, 1, height, true);
        draw_rect(f, DRAW_SIZE - 4, y, 3, bar, true);
    }
}

int ui_menu(const char *title, const char *const *items, unsigned count, unsigned *selected, bool small, int32_t idle_ms)
{
    if (!count) return UI_BACK;
    const unsigned scale = small ? 1 : 2, row_h = small ? 17 : 24, rows = small ? 10 : 7;
    unsigned sel = *selected < count ? *selected : 0, first = 0;
    screen_set_mode(DISPLAY_STANDARD);
    for (bool redraw = true;;) {
        if (sel < first) first = sel;
        if (sel >= first + rows) first = sel - rows + 1;
        if (redraw) {
            draw_menu(title, items, count, sel, first, rows, scale, row_h);
            if (!screen_show()) return UI_FAILED;
            redraw = false;
        }
        input_event_t e;
        const int64_t until = idle_ms < 0 ? INT64_MAX : esp_timer_get_time() + (int64_t)idle_ms * 1000;
        if (!ui_wait(&e, until)) {
            if (screen_failed()) return UI_FAILED;
            *selected = sel;
            return UI_TIMEOUT;
        }
        switch (e.type) {
        case IN_BOOT: sel = (sel + 1) % count; redraw = true; break;
        case IN_BOOT_HOLD: sel = (sel + count - 1) % count; redraw = true; break;
        case IN_PWR: *selected = sel; return (int)sel;
        case IN_BOTH: case IN_TOUCH_HOLD: case IN_SWIPE_RIGHT: *selected = sel; return UI_BACK;
        case IN_TAP: {
            const int r = (e.y - (TITLE_H + 4)) / (int)row_h;
            if (e.y < TITLE_H) { *selected = sel; return UI_BACK; } /* tapping the title goes back */
            if (r >= 0 && r < (int)rows && first + (unsigned)r < count) {
                sel = first + (unsigned)r;
                *selected = sel;
                return (int)sel;
            }
            break;
        }
        case IN_SWIPE_UP: /* finger moves up: show the next page */
            if (first + rows < count) { first += rows; sel = first; redraw = true; }
            break;
        case IN_SWIPE_DOWN:
            if (first) { first = first > rows ? first - rows : 0; sel = first; redraw = true; }
            break;
        default: break;
        }
    }
}

bool ui_notice(const char *title, const char *line1, const char *line2, int32_t timeout_ms)
{
    if (!screen_message(title, line1, line2, "PRESS ANY BUTTON")) return false;
    input_event_t e;
    input_flush();
    (void)ui_wait(&e, timeout_ms < 0 ? INT64_MAX : esp_timer_get_time() + (int64_t)timeout_ms * 1000);
    return !screen_failed();
}
