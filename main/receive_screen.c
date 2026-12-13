#include "receive_screen.h"
#include "draw.h"
#include "receive.h"
#include "screen.h"
#include "ui.h"
#include "esp_timer.h"
#include <stdio.h>
#include <string.h>

#define IDLE_US (5 * 60 * 1000000LL) /* leave after five minutes without a phone or a press */
#define PROGRESS_REDRAW_US 2000000   /* progress alone redraws at most this often */
#define CENTER(f, y, text, scale) draw_text_centered(f, y, text, scale, true)

static void megabytes(char *out, size_t size, int64_t bytes)
{
    const int64_t tenths = (bytes * 10 + 524288) / 1048576;
    snprintf(out, size, "%lld.%lld", (long long)(tenths / 10), (long long)(tenths % 10));
}

static void draw_fitted(uint8_t *f, int y, const char *prefix, const char *text, unsigned scale)
{
    char line[48], fitted[40];
    const unsigned room = scale == 1 ? 32 : 15;
    const unsigned used = (unsigned)strlen(prefix);
    draw_fit(fitted, sizeof(fitted), text, room > used ? room - used : 1);
    snprintf(line, sizeof(line), "%s%s", prefix, fitted);
    CENTER(f, y, line, scale);
}

static void draw(const receive_status_t *s)
{
    uint8_t *f = screen_frame();
    draw_fill(f, false);
    ui_draw_header(f, "RECEIVE");
    char line[64], a[24], b[24];
    switch (s->phase) {
    case RECEIVE_OFF:
    case RECEIVE_JOINING:
        CENTER(f, 52, "JOINING", 2);
        CENTER(f, 72, "WI-FI", 2);
        draw_fitted(f, 104, "", s->ssid, 1);
        if (s->error[0]) draw_fitted(f, 124, "", s->error, 1);
        break;
    case RECEIVE_NO_WIFI_FILE:
        CENTER(f, 40, "NO WI-FI SET", 2);
        CENTER(f, 70, "PUT WIFI.TXT ON THE", 1);
        CENTER(f, 82, "SD CARD WITH TWO LINES:", 1);
        CENTER(f, 104, "SSID=YOUR NETWORK", 1);
        CENTER(f, 116, "PASSWORD=ITS PASSWORD", 1);
        CENTER(f, 138, "2.4 GHZ NETWORKS ONLY", 1);
        break;
    case RECEIVE_NO_WIFI:
        CENTER(f, 46, "NO WI-FI", 2);
        draw_fitted(f, 80, "", s->ssid, 1);
        draw_fitted(f, 98, "", s->error[0] ? s->error : "COULD NOT CONNECT", 1);
        CENTER(f, 128, "CHECK WIFI.TXT", 1);
        break;
    case RECEIVE_FAILED:
        CENTER(f, 60, "CANNOT START", 2);
        draw_fitted(f, 96, "", s->error, 1);
        break;
    case RECEIVE_READY:
        CENTER(f, 38, "ON THE PHONE:", 1);
        CENTER(f, 54, "SHARE > QUICK", 2);
        CENTER(f, 74, "SHARE >", 2);
        CENTER(f, 94, "INKFRAME", 2);
        if (s->error[0]) draw_fitted(f, 122, "", s->error, 1);
        else if (s->saved) {
            snprintf(line, sizeof(line), "SAVED %u PHOTO%s", s->saved, s->saved == 1 ? "" : "S");
            CENTER(f, 122, line, 1);
            draw_fitted(f, 134, "LAST: ", s->last_saved, 1);
        } else {
            draw_fitted(f, 122, "WI-FI ", s->ssid, 1);
        }
        draw_fitted(f, 152, "", s->ip, 1);
        break;
    case RECEIVE_CONNECTED:
        draw_fitted(f, 40, "FROM ", s->peer, 1);
        if (s->pin[0]) {
            CENTER(f, 62, "PIN", 2);
            CENTER(f, 86, s->pin, 4);
            CENTER(f, 128, "SAME AS ON THE PHONE?", 1);
        } else {
            CENTER(f, 80, "CONNECTING", 2);
        }
        break;
    case RECEIVE_RECEIVING: {
        draw_fitted(f, 38, "FROM ", s->peer, 1);
        draw_fitted(f, 56, "", s->file[0] ? s->file : "...", 1);
        const int w = 180, x = 10, y = 76, h = 20;
        draw_rect(f, x, y, w, h, true);
        draw_rect(f, x + 2, y + 2, w - 4, h - 4, false);
        const int64_t total = s->bytes_total > 0 ? s->bytes_total : 1;
        const int fill = (int)((int64_t)(w - 8) * (s->bytes_done < total ? s->bytes_done : total) / total);
        draw_rect(f, x + 4, y + 4, fill, h - 8, true);
        megabytes(a, sizeof(a), s->bytes_done);
        megabytes(b, sizeof(b), s->bytes_total);
        snprintf(line, sizeof(line), "%s / %s MB", a, b);
        CENTER(f, 106, line, 2);
        if (s->saved) { snprintf(line, sizeof(line), "SAVED %u", s->saved); CENTER(f, 132, line, 1); }
        snprintf(line, sizeof(line), "PIN %s", s->pin);
        CENTER(f, 150, line, 1);
        break;
    }
    }
    ui_draw_footer(f, UI_FOOTER_BACK, "BACK", false);
}

bool receive_screen(char *last_saved, size_t size)
{
    if (size) last_saved[0] = 0;
    screen_set_mode(DISPLAY_STANDARD);
    if (!receive_start()) return ui_notice("CANNOT START", "OUT OF MEMORY", "", 10000);
    receive_status_t s, shown = {.version = UINT32_MAX};
    int64_t last_draw = 0, last_press = esp_timer_get_time();
    bool ok = true;
    for (;;) {
        receive_status(&s);
        const int64_t now = esp_timer_get_time();
        /* Progress alone redraws only every couple of seconds: each refresh takes the panel a moment. */
        const bool only_progress = s.phase == shown.phase && s.phase == RECEIVE_RECEIVING && s.saved == shown.saved &&
                                   !strcmp(s.file, shown.file) && !strcmp(s.error, shown.error);
        if (s.version != shown.version && (!only_progress || now - last_draw >= PROGRESS_REDRAW_US) && !input_pending()) {
            draw(&s);
            if (!screen_show()) { ok = false; break; }
            shown = s;
            last_draw = esp_timer_get_time();
        }
        const int64_t busy = s.last_activity > last_press ? s.last_activity : last_press;
        if (s.phase != RECEIVE_RECEIVING && s.phase != RECEIVE_CONNECTED && now - busy > IDLE_US) break;
        input_event_t e;
        if (!ui_wait(&e, esp_timer_get_time() + 500000)) {
            if (screen_failed()) { ok = false; break; }
            continue;
        }
        last_press = esp_timer_get_time();
        if (e.type == IN_BOOT || e.type == IN_PWR || e.type == IN_BOTH || e.type == IN_TOUCH_HOLD ||
            e.type == IN_SWIPE_RIGHT || (e.type == IN_TAP && e.y >= UI_FOOT_Y))
            break;
    }
    if (ok && !screen_message("RECEIVE", "TURNING WI-FI OFF", "", "")) ok = false;
    receive_stop();
    receive_status(&s);
    if (s.saved && size) snprintf(last_saved, size, "%s", s.last_saved);
    input_wait_release();
    return ok;
}
