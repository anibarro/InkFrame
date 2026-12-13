#include "ui.h"
#include "battery.h"
#include "clock.h"
#include "draw.h"
#include "screen.h"
#include "esp_timer.h"
#include <stdio.h>
#include <stdlib.h>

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

#define FOOT_H 32
#define VIEW_Y UI_HEAD_H
#define VIEW_H (UI_FOOT_Y - UI_HEAD_H)
#define ROW_H 35
#define SECTION_H 20
#define ROW_W (DRAW_SIZE - 4) /* the scroll bar takes the rest */
#define PAD 8

static int entry_h(const ui_entry_t *e) { return e->kind == UI_HEADER ? SECTION_H : ROW_H; }
static bool selectable(const ui_entry_t *e) { return e->kind != UI_HEADER; }

/* The entry after the last one that fits on a page starting at `first`. A page that has to stop inside a
 * section stops before that section instead, so a page is whole sections when they fit. */
static unsigned page_end(const ui_entry_t *entries, unsigned count, unsigned first)
{
    int used = 0;
    unsigned i = first;
    while (i < count && used + entry_h(&entries[i]) <= VIEW_H) used += entry_h(&entries[i++]);
    if (i == first) return first + 1;
    if (i < count && entries[i].kind != UI_HEADER)
        for (unsigned k = i; k > first; --k)
            if (entries[k - 1].kind == UI_HEADER && k - 1 > first) { i = k - 1; break; }
    if (i < count && i - 1 > first && entries[i - 1].kind == UI_HEADER) --i;
    return i;
}

static unsigned page_start_of(const ui_entry_t *entries, unsigned count, unsigned index)
{
    unsigned start = 0, end;
    while ((end = page_end(entries, count, start)) <= index && end < count) start = end;
    return start;
}

static unsigned page_count(const ui_entry_t *entries, unsigned count)
{
    unsigned pages = 0;
    for (unsigned i = 0; i < count; i = page_end(entries, count, i)) ++pages;
    return pages;
}

static void fill_box(uint8_t *f, int x, int y, int w, int h, bool black) { draw_rect(f, x, y, w, h, black); }
static void outline(uint8_t *f, int x, int y, int w, int h, int t, bool black)
{
    fill_box(f, x, y, w, t, black); fill_box(f, x, y + h - t, w, t, black);
    fill_box(f, x, y, t, h, black); fill_box(f, x + w - t, y, t, h, black);
}

/* 20x20 icons made of boxes; `fg` is the ink, so they work on black and on white. */
static void draw_icon(uint8_t *f, int x, int y, ui_icon_t icon, bool fg)
{
    switch (icon) {
    case UI_ICON_FRAME:
        outline(f, x, y + 2, 20, 16, 2, fg);
        fill_box(f, x + 5, y + 6, 3, 3, fg);
        for (int r = 0; r < 6; ++r) fill_box(f, x + 11 - r, y + 10 + r - 1, 2 * r + 1, 1, fg);
        break;
    case UI_ICON_PHOTOS:
        outline(f, x + 5, y, 15, 13, 2, fg);
        fill_box(f, x, y + 7, 16, 13, fg);
        fill_box(f, x + 2, y + 9, 12, 9, !fg);
        fill_box(f, x + 5, y + 12, 6, 3, fg);
        break;
    case UI_ICON_VIDEO:
        outline(f, x, y + 2, 20, 16, 2, fg);
        for (int c = 0; c < 6; ++c) { const int h = 11 - 2 * c; fill_box(f, x + 7 + c, y + 10 - h / 2, 1, h, fg); }
        break;
    case UI_ICON_SETTINGS:
        for (int k = 0; k < 3; ++k) {
            const int ly = y + 3 + 6 * k, knob = k == 0 ? 4 : k == 1 ? 12 : 7;
            fill_box(f, x, ly, 20, 2, fg);
            fill_box(f, x + knob, ly - 2, 5, 6, fg);
            fill_box(f, x + knob + 1, ly - 1, 3, 4, !fg);
            fill_box(f, x + knob + 2, ly, 1, 2, fg);
        }
        break;
    case UI_ICON_POWER:
        for (int dy = -9; dy <= 9; ++dy) for (int dx = -9; dx <= 9; ++dx) {
            const int d2 = dx * dx + dy * dy;
            if (d2 >= 49 && d2 <= 81 && !(dy < 0 && dx >= -3 && dx <= 3)) draw_pixel(f, x + 10 + dx, y + 10 + dy, fg);
        }
        fill_box(f, x + 9, y, 3, 10, fg);
        break;
    case UI_ICON_RECEIVE: /* an arrow down into a tray */
        fill_box(f, x + 9, y, 3, 8, fg);
        for (int r = 0; r < 6; ++r) fill_box(f, x + 5 + r, y + 7 + r, 11 - 2 * r, 1, fg);
        fill_box(f, x, y + 18, 20, 2, fg);
        fill_box(f, x, y + 12, 2, 8, fg);
        fill_box(f, x + 18, y + 12, 2, 8, fg);
        break;
    default: break;
    }
}

static bool status_on;
static int status_percent = -1;
static char status_time[8] = "--:--";

void ui_show_status(bool on)
{
    status_on = on;
    if (!on) return;
    status_percent = battery_percent();
    struct tm now;
    if (clock_get(&now)) snprintf(status_time, sizeof(status_time), "%02d:%02d", now.tm_hour, now.tm_min);
    else snprintf(status_time, sizeof(status_time), "--:--");
}

/* Battery above, time below, small and white on the black title bar. */
static void draw_status(uint8_t *f)
{
    const int right = DRAW_SIZE - PAD;
    draw_text(f, right - draw_text_width(status_time, 1), 16, status_time, 1, false);
    const int bx = right - 22, by = 4; /* body 20x9 and a 2 px tip */
    outline(f, bx, by, 20, 9, 1, false);
    fill_box(f, bx + 20, by + 3, 2, 3, false);
    if (status_percent >= 0) {
        fill_box(f, bx + 2, by + 2, 16 * status_percent / 100, 5, false);
        char text[8];
        snprintf(text, sizeof(text), "%d%%", status_percent);
        draw_text(f, bx - 4 - draw_text_width(text, 1), by + 1, text, 1, false);
    } else {
        draw_text(f, bx - 4 - draw_text_width("--", 1), by + 1, "--", 1, false);
    }
}

void ui_draw_status_bar(uint8_t *f)
{
    ui_show_status(true);
    ui_show_status(false);
    fill_box(f, 0, 0, DRAW_SIZE, UI_STATUS_BAR_H, true);
    draw_text(f, 4, 2, status_time, 1, false);
    const int bx = DRAW_SIZE - 4 - 22, by = 1;
    outline(f, bx, by, 20, 9, 1, false);
    fill_box(f, bx + 20, by + 3, 2, 3, false);
    if (status_percent >= 0) {
        fill_box(f, bx + 2, by + 2, 16 * status_percent / 100, 5, false);
        char text[8];
        snprintf(text, sizeof(text), "%d%%", status_percent);
        draw_text(f, bx - 4 - draw_text_width(text, 1), by + 1, text, 1, false);
    }
}

void ui_draw_header(uint8_t *f, const char *title)
{
    fill_box(f, 0, 0, DRAW_SIZE, UI_HEAD_H, true);
    char text[24];
    draw_fit(text, sizeof(text), title, 15);
    draw_text(f, PAD, (UI_HEAD_H - 14) / 2, text, 2, false);
    if (status_on) draw_status(f);
}

#define FOOT_BTN_Y (UI_FOOT_Y + 3)
#define FOOT_BTN_H (FOOT_H - 6)
#define BACK_W 100 /* the back button when the arrows share the bar */
#define ARROW_W 44
#define ARROW_X(n) (4 + BACK_W + 4 + (n) * (ARROW_W + 4)) /* 0: up, 1: down */

static void draw_back_button(uint8_t *f, int x, int w, const char *label, bool selected)
{
    /* A solid bar: white on black, or black in a white frame when selected. */
    fill_box(f, x, FOOT_BTN_Y, w, FOOT_BTN_H, true);
    if (selected) fill_box(f, x + 3, FOOT_BTN_Y + 3, w - 6, FOOT_BTN_H - 6, false);
    char text[40];
    snprintf(text, sizeof(text), "< %.20s", label);
    draw_text(f, x + (w - draw_text_width(text, 2)) / 2, FOOT_BTN_Y + (FOOT_BTN_H - 14) / 2, text, 2, selected);
}

/* A page arrow: solid when there is a page that way, a plain frame when there is not. */
static void draw_arrow_button(uint8_t *f, int x, bool up, bool enabled)
{
    if (enabled) fill_box(f, x, FOOT_BTN_Y, ARROW_W, FOOT_BTN_H, true);
    else outline(f, x, FOOT_BTN_Y, ARROW_W, FOOT_BTN_H, 2, true);
    const int cx = x + ARROW_W / 2, cy = FOOT_BTN_Y + FOOT_BTN_H / 2;
    for (int r = 0; r < 7; ++r) {
        const int y = up ? cy - 4 + r : cy + 4 - r;
        fill_box(f, cx - r, y, 2 * r + 1, 1, !enabled);
    }
}

void ui_draw_button(uint8_t *f, int x, int y, int w, int h, const char *label, bool solid)
{
    if (solid) fill_box(f, x, y, w, h, true); else outline(f, x, y, w, h, 2, true);
    draw_text(f, x + (w - draw_text_width(label, 2)) / 2, y + (h - 14) / 2, label, 2, !solid);
}

void ui_draw_footer(uint8_t *f, ui_footer_t style, const char *label, bool selected)
{
    if (style == UI_FOOTER_BACK) { draw_back_button(f, 4, DRAW_SIZE - 8, label, selected); return; }
    /* A dashed frame with a power symbol: black when selected. */
    const int x = 4, y = FOOT_BTN_Y, w = DRAW_SIZE - 8, h = FOOT_BTN_H;
    if (selected) fill_box(f, x, y, w, h, true);
    else for (int i = 0; i < w; i += 6) {
        fill_box(f, x + i, y, 4, 2, true); fill_box(f, x + i, y + h - 2, 4, 2, true);
        if (i < h) { fill_box(f, x, y + i, 2, 4, true); fill_box(f, x + w - 2, y + i, 2, 4, true); }
    }
    const bool ink = !selected;
    const int tw = draw_text_width(label, 2), total = 20 + 8 + tw, x0 = (DRAW_SIZE - total) / 2;
    draw_icon(f, x0, y + (h - 20) / 2, UI_ICON_POWER, ink);
    draw_text(f, x0 + 28, y + (h - 14) / 2, label, 2, ink);
}

static void draw_row(uint8_t *f, int y, const ui_entry_t *e, bool selected)
{
    if (e->kind == UI_HEADER) {
        /* Small label with a rule running on to the edge. */
        draw_text(f, PAD, y + 10, e->label, 1, true);
        const int x = PAD + draw_text_width(e->label, 1) + 5;
        fill_box(f, x, y + 13, ROW_W - PAD - x, 1, true);
        return;
    }
    const bool fg = !selected; /* ink: black on white, white on a selected (black) row */
    if (selected) fill_box(f, 0, y, ROW_W, ROW_H, true);
    else for (int x = PAD; x < ROW_W - PAD; x += 2) draw_pixel(f, x, y + ROW_H - 1, true);
    int x = PAD;
    if (e->icon != UI_ICON_NONE) { draw_icon(f, x, y + (ROW_H - 20) / 2, e->icon, fg); x += 30; }
    int right = ROW_W - PAD;
    if (e->kind == UI_TOGGLE) {
        const int w = 34, h = 18, sx = right - w, sy = y + (ROW_H - h) / 2;
        outline(f, sx, sy, w, h, 2, fg);
        if (e->on) { fill_box(f, sx, sy, w, h, fg); fill_box(f, sx + w - 14, sy + 3, 11, h - 6, !fg); }
        else fill_box(f, sx + 4, sy + 4, 10, h - 8, fg);
        right = sx - 6;
    } else if (e->kind == UI_ITEM && e->value) {
        const int tw = draw_text_width(e->value, 2), w = tw + 12, h = 24, sx = right - w, sy = y + (ROW_H - h) / 2;
        outline(f, sx, sy, w, h, 2, fg);
        draw_text(f, sx + 6, sy + (h - 14) / 2, e->value, 2, fg);
        right = sx - 6;
    } else if (e->kind == UI_LINK) {
        draw_text(f, right - 12, y + (ROW_H - 14) / 2, ">", 2, fg);
        right -= 18;
    }
    char text[40];
    draw_fit(text, sizeof(text), e->label, (unsigned)((right - x) / 12));
    draw_text(f, x, y + (ROW_H - 14) / 2, text, 2, fg);
}

static void draw_list(const char *title, const ui_entry_t *entries, unsigned count, unsigned selected, unsigned first,
                      ui_footer_t footer, const char *footer_label)
{
    uint8_t *f = screen_frame();
    draw_fill(f, false);
    ui_draw_header(f, title);
    const unsigned end = page_end(entries, count, first), pages = page_count(entries, count);
    int y = VIEW_Y;
    for (unsigned i = first; i < end; ++i) { draw_row(f, y, &entries[i], i == selected); y += entry_h(&entries[i]); }
    if (pages > 1) {
        char page[24];
        unsigned number = 1;
        for (unsigned i = 0; i < first; i = page_end(entries, count, i)) ++number;
        snprintf(page, sizeof(page), "%u/%u", number, pages);
        draw_text(f, DRAW_SIZE - PAD - draw_text_width(page, 1), (UI_HEAD_H - 7) / 2, page, 1, false);
        const int thumb = VIEW_H / (int)pages;
        fill_box(f, DRAW_SIZE - 2, VIEW_Y, 1, VIEW_H, true);
        fill_box(f, DRAW_SIZE - 3, VIEW_Y + thumb * (int)(number - 1), 3, thumb, true);
    }
    if (pages > 1 && footer == UI_FOOTER_BACK) {
        /* With several pages the bar also holds the page arrows. */
        draw_back_button(f, 4, BACK_W, footer_label, selected == count);
        draw_arrow_button(f, ARROW_X(0), true, first > 0);
        draw_arrow_button(f, ARROW_X(1), false, end < count);
    } else ui_draw_footer(f, footer, footer_label, selected == count);
}

/* The next or previous stop for the buttons: entries that can be picked, then the bottom button. */
static unsigned step(const ui_entry_t *entries, unsigned count, unsigned from, int dir)
{
    unsigned i = from;
    for (unsigned n = 0; n <= count + 1; ++n) {
        i = (unsigned)((int)(i + count + 1 + (unsigned)dir) % (int)(count + 1));
        if (i == count || selectable(&entries[i])) return i;
    }
    return from;
}

static unsigned first_pickable(const ui_entry_t *entries, unsigned count, unsigned from, unsigned to)
{
    for (unsigned i = from; i < to; ++i) if (selectable(&entries[i])) return i;
    return from < count ? from : count;
}

int ui_list(const char *title, const ui_entry_t *entries, unsigned count, unsigned *selected,
            ui_footer_t footer, const char *footer_label, int32_t idle_ms)
{
    unsigned sel = *selected <= count ? *selected : 0;
    if (sel < count && !selectable(&entries[sel])) sel = first_pickable(entries, count, sel, count);
    unsigned first = page_start_of(entries, count, sel < count ? sel : (count ? count - 1 : 0));
    screen_set_mode(DISPLAY_STANDARD);
    unsigned shown = first; /* the page on the panel: taps are meant for what the person saw */
    for (bool redraw = true;;) {
        /* A refresh takes over half a second, so presses pile up behind it. Draw only once they are all handled,
         * instead of one refresh for each. */
        if (redraw && !input_pending()) {
            draw_list(title, entries, count, sel, first, footer, footer_label);
            if (!screen_show()) return UI_FAILED;
            redraw = false;
            shown = first;
        }
        input_event_t e;
        const int64_t until = idle_ms < 0 ? INT64_MAX : esp_timer_get_time() + (int64_t)idle_ms * 1000;
        if (!ui_wait(&e, until)) {
            if (screen_failed()) return UI_FAILED;
            *selected = sel;
            return UI_TIMEOUT;
        }
        const unsigned end = page_end(entries, count, first), pages = page_count(entries, count);
        const unsigned shown_end = page_end(entries, count, shown);
        switch (e.type) {
        case IN_BOOT: case IN_BOOT_HOLD: {
            sel = step(entries, count, sel, e.type == IN_BOOT ? 1 : -1);
            if (sel < count) first = page_start_of(entries, count, sel);
            redraw = true;
            break;
        }
        case IN_PWR:
            *selected = sel;
            return sel == count ? (footer == UI_FOOTER_BACK ? UI_BACK : UI_FOOTER) : (int)sel;
        case IN_BOTH: case IN_TOUCH_HOLD: case IN_SWIPE_RIGHT: *selected = sel; return UI_BACK;
        case IN_TAP: {
            *selected = sel;
            if (e.y >= UI_FOOT_Y) {
                if (footer == UI_FOOTER_BACK && pages > 1 && e.x >= ARROW_X(0) - 2) {
                    if (e.x < ARROW_X(1) - 2) goto page_up;
                    goto page_down;
                }
                *selected = count;
                return footer == UI_FOOTER_BACK ? UI_BACK : UI_FOOTER;
            }
            if (e.y < UI_HEAD_H) { if (footer == UI_FOOTER_BACK) return UI_BACK; break; }
            int y = VIEW_Y;
            for (unsigned i = shown; i < shown_end; ++i) {
                const int h = entry_h(&entries[i]);
                if (e.y >= y && e.y < y + h) {
                    if (!selectable(&entries[i])) break;
                    *selected = i;
                    return (int)i;
                }
                y += h;
            }
            break;
        }
        case IN_SWIPE_UP: /* finger moves up: show the next page */
        page_down:
            if (end < count) { first = end; sel = first_pickable(entries, count, first, page_end(entries, count, first)); redraw = true; }
            break;
        case IN_SWIPE_DOWN:
        page_up:
            if (first) {
                unsigned start = 0, next;
                while ((next = page_end(entries, count, start)) < first) start = next;
                first = start; sel = first_pickable(entries, count, first, page_end(entries, count, first)); redraw = true;
            }
            break;
        default: break;
        }
    }
}

int ui_menu(const char *title, const char *const *items, unsigned count, unsigned *selected, int32_t idle_ms)
{
    if (!count) return UI_BACK;
    ui_entry_t *entries = calloc(count, sizeof(*entries));
    if (!entries) return UI_BACK;
    for (unsigned i = 0; i < count; ++i) entries[i] = (ui_entry_t){.kind = UI_ITEM, .label = items[i]};
    const int choice = ui_list(title, entries, count, selected, UI_FOOTER_BACK, "BACK", idle_ms);
    free(entries);
    return choice;
}

bool ui_notice(const char *title, const char *line1, const char *line2, int32_t timeout_ms)
{
    if (!screen_message(title, line1, line2, "PRESS ANY BUTTON")) return false;
    input_event_t e;
    input_flush();
    (void)ui_wait(&e, timeout_ms < 0 ? INT64_MAX : esp_timer_get_time() + (int64_t)timeout_ms * 1000);
    return !screen_failed();
}
