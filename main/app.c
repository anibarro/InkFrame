#include "board.h"
#include "clock.h"
#include "draw.h"
#include "input.h"
#include "photo.h"
#include "receive_screen.h"
#include "screen.h"
#include "settings.h"
#include "storage.h"
#include "touch.h"
#include "ui.h"
#include "video_player.h"
#include "ws154_pins.h"
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "inkframe";

/* Survives deep sleep: which photo is on the panel. */
#define RTC_MAGIC 0x494b4631u
RTC_DATA_ATTR static struct {
    uint32_t magic;
    char current[STORAGE_NAME_BYTES];
} rtc;

typedef enum { STEP_NONE, STEP_SHOW, STEP_NEXT, STEP_PREV } step_t;

static const char *const photo_exts[] = {".jpg", ".jpeg", ".png"};

static void fail_and_restart(void)
{
    ESP_LOGE(TAG, "panel failed, restarting");
    vTaskDelay(pdMS_TO_TICKS(2000));
    esp_restart();
}

/* The photo on the panel stays; the board wakes on a button, touch if enabled, or the slideshow timer. */
static void __attribute__((noreturn)) sleep_now(void)
{
    const settings_t *s = settings_get();
    screen_close();
    storage_unmount();
    board_deep_sleep(s->slideshow_minutes * 60u, s->touch_wake);
}

static void sleep_with_message(const char *title, const char *line)
{
    if (!screen_message(title, line, "PRESS BOOT OR PWR TO WAKE", "")) fail_and_restart();
    screen_close();
    storage_unmount();
    board_deep_sleep(0, settings_get()->touch_wake);
}

/* TURN OFF: really off on the battery (the panel keeps the picture); on USB the board cannot cut its own
 * power, so it sleeps instead, and says so. */
static void power_off(void)
{
    if (!screen_message("OFF", "PRESS PWR TO TURN ON", "HOLD IT FOR 2 SECONDS", "")) fail_and_restart();
    screen_close();
    storage_unmount();
    board_power_off();
    sleep_with_message("SLEEPING", "USB POWER KEEPS IT ON");
}

/* "name.png" for "name.jpg" or "name.jpeg"; false for any other name. */
static bool png_twin(const char *name, char *out, size_t size)
{
    const char *ext = strrchr(name, '.');
    if (!ext || (strcasecmp(ext, ".jpg") && strcasecmp(ext, ".jpeg"))) return false;
    const int n = snprintf(out, size, "%.*s.png", (int)(ext - name), name);
    return n > 0 && (size_t)n < size;
}

static bool listed(const file_list_t *list, const char *name)
{
    for (size_t i = 0; i < list->count; ++i) if (!strcasecmp(list->names[i], name)) return true;
    return false;
}

/* InkFrame Studio saves each photo twice: name.jpg, and name.png with the panel's exact shades. Only
 * the PNG is shown, so the slideshow does not show the same photo twice. */
static void drop_jpeg_twins(file_list_t *photos)
{
    char twin[STORAGE_NAME_BYTES];
    size_t kept = 0;
    for (size_t i = 0; i < photos->count; ++i) {
        if (png_twin(photos->names[i], twin, sizeof(twin)) && listed(photos, twin)) continue;
        if (kept != i) memcpy(photos->names[kept], photos->names[i], STORAGE_NAME_BYTES);
        ++kept;
    }
    photos->count = kept;
}

/* frame_only: leave out the photos the person took out of the photo frame. */
static bool load_photos(file_list_t *photos, bool frame_only)
{
    *photos = (file_list_t){0};
    if (storage_mount() != ESP_OK) return false;
    if (!storage_list(STORAGE_PHOTOS, photo_exts, 3, photos)) return false;
    drop_jpeg_twins(photos);
    if (frame_only) storage_frame_filter(photos);
    return true;
}

static void remember(const char *name)
{
    rtc.magic = RTC_MAGIC;
    snprintf(rtc.current, sizeof(rtc.current), "%s", name);
}

/* Shows photo idx; with skip_bad, tries the following ones until one decodes (the slideshow should not
 * sleep on an error message). Returns the shown index, or -1 if the panel failed. */
static int show(const file_list_t *photos, int idx, bool skip_bad)
{
    const size_t n = photos->count;
    for (size_t tries = 0; tries < (skip_bad ? n : 1); ++tries) {
        const int i = (int)((idx + tries) % n);
        const photo_result_t r = photo_show(photos->names[i]);
        if (r == PHOTO_PANEL_ERROR) return -1;
        remember(photos->names[i]);
        if (r == PHOTO_OK) return i;
    }
    return idx;
}

/* Photo frame: shows a photo, follows buttons and touch while awake, then sleeps. Returns only when
 * the person asks for the menu, or when there are no photos to show. */
static void photo_frame(step_t step, bool sleep_at_once)
{
    file_list_t photos;
    if (!load_photos(&photos, true) || !photos.count) {
        storage_free(&photos);
        if (sleep_at_once) sleep_with_message("NO PHOTOS", "NONE ON THE CARD OR PICKED");
        if (!ui_notice("NO PHOTOS", "PUT JPG OR PNG IN /PHOTOS", "AND PICK THEM IN PHOTO FRAME", 10000)) fail_and_restart();
        return;
    }
    const int n = (int)photos.count;
    int idx = rtc.magic == RTC_MAGIC ? storage_find(&photos, rtc.current) : -1;
    char twin[STORAGE_NAME_BYTES];
    if (idx < 0 && rtc.magic == RTC_MAGIC && png_twin(rtc.current, twin, sizeof(twin))) idx = storage_find(&photos, twin);
    if (idx < 0) { idx = 0; step = STEP_SHOW; } /* the remembered photo is gone: start from the first */
    if (step == STEP_NEXT) idx = (idx + 1) % n;
    if (step == STEP_PREV) idx = (idx + n - 1) % n;
    if (step != STEP_NONE && (idx = show(&photos, idx, sleep_at_once)) < 0) fail_and_restart();
    if (sleep_at_once) { storage_free(&photos); sleep_now(); }
    input_flush();
    for (;;) {
        input_event_t e;
        const int64_t until = input_last_activity() + (int64_t)settings_get()->awake_seconds * 1000000;
        if (!ui_wait(&e, until)) {
            if (screen_failed()) fail_and_restart();
            /* Activity that produced no event (a finger still down) extends the wait. */
            if (esp_timer_get_time() < input_last_activity() + (int64_t)settings_get()->awake_seconds * 1000000) continue;
            storage_free(&photos);
            sleep_now();
        }
        int move = 0;
        switch (e.type) {
        case IN_BOOT: case IN_SWIPE_LEFT: move = 1; break;
        case IN_PWR: case IN_SWIPE_RIGHT: move = -1; break;
        case IN_TAP: move = e.x >= 100 ? 1 : -1; break;
        case IN_BOTH: case IN_TOUCH_HOLD: case IN_PWR_HOLD:
            storage_free(&photos);
            input_wait_release();
            return;
        default: break;
        }
        if (move && (idx = show(&photos, (idx + n + move) % n, false)) < 0) fail_and_restart();
        input_flush(); /* presses made while the panel was busy refreshing are stale */
    }
}

/* SLEEP seconds passed with no input in a menu: the board shows the photo frame's photo and sleeps. */
static void idle_sleep(void) __attribute__((noreturn));
static void idle_sleep(void)
{
    photo_frame(STEP_SHOW, true);
    sleep_now(); /* not reached: photo_frame sleeps at once */
}

/* PHOTOS: RECEIVE (photos from a phone with Quick Share), then every photo on the card. */
static void choose_photo(void)
{
    char focus[STORAGE_NAME_BYTES] = "";
    if (rtc.magic == RTC_MAGIC) snprintf(focus, sizeof(focus), "%s", rtc.current);
    for (;;) {
        file_list_t photos;
        if (!load_photos(&photos, false)) photos.count = 0;
        ui_entry_t *entries = calloc(photos.count + 1, sizeof(*entries));
        if (!entries) { storage_free(&photos); return; }
        entries[0] = (ui_entry_t)UI_GO("RECEIVE", UI_ICON_RECEIVE);
        for (size_t i = 0; i < photos.count; ++i) entries[i + 1] = (ui_entry_t){.kind = UI_ITEM, .label = photos.names[i]};
        const int found = focus[0] ? storage_find(&photos, focus) : -1;
        unsigned selected = found < 0 ? 0 : (unsigned)found + 1;
        const int choice = ui_list("PHOTOS", entries, (unsigned)photos.count + 1, &selected, UI_FOOTER_BACK, "BACK",
                                   settings_get()->awake_seconds * 1000);
        if (choice > 0) remember(photos.names[choice - 1]);
        free(entries);
        storage_free(&photos);
        if (choice == UI_FAILED) fail_and_restart();
        if (choice == UI_TIMEOUT) idle_sleep();
        if (choice > 0) { photo_frame(STEP_SHOW, false); return; }
        if (choice < 0) return;
        /* RECEIVE: afterwards the list opens on the last photo that came in. */
        if (!receive_screen(focus, sizeof(focus))) fail_and_restart();
        if (!focus[0] && rtc.magic == RTC_MAGIC) snprintf(focus, sizeof(focus), "%s", rtc.current);
    }
}

/* ---- Settings ---- */

static const uint16_t slideshow_steps[] = {0, 1, 5, 15, 30, 60, 180, 720, 1440};
static const uint8_t awake_steps[] = {10, 20, 30, 60, 120};

static void slideshow_text(char *out, size_t size, uint16_t minutes)
{
    if (!minutes) snprintf(out, size, "OFF");
    else if (minutes < 60) snprintf(out, size, "%u MIN", minutes);
    else snprintf(out, size, "%u H", minutes / 60);
}

static void touch_test(void)
{
    uint8_t *f = screen_frame();
    screen_set_mode(DISPLAY_STANDARD);
    input_event_t e = {.type = IN_NONE};
    for (bool first = true;; first = false) {
        draw_fill(f, false);
        ui_draw_header(f, "TOUCH TEST");
        if (first) {
            draw_text_centered(f, 70, "TOUCH THE", 2, true);
            draw_text_centered(f, 90, "SCREEN", 2, true);
        } else {
            const char *name = e.type == IN_TAP ? "TAP" : e.type == IN_TOUCH_HOLD ? "HOLD" : e.type == IN_SWIPE_LEFT ? "SWIPE LEFT"
                             : e.type == IN_SWIPE_RIGHT ? "SWIPE RIGHT" : e.type == IN_SWIPE_UP ? "SWIPE UP"
                             : e.type == IN_SWIPE_DOWN ? "SWIPE DOWN" : e.type == IN_BOOT ? "BOOT" : e.type == IN_PWR ? "PWR" : "HOLD BUTTON";
            char text[32];
            draw_text_centered(f, 48, name, 2, true);
            if (e.type == IN_TAP || e.type == IN_TOUCH_HOLD) {
                snprintf(text, sizeof(text), "X %d  Y %d", e.x, e.y);
                draw_text_centered(f, 76, text, 2, true);
                draw_rect(f, e.x - 10, e.y, 21, 1, true);
                draw_rect(f, e.x, e.y - 10, 1, 21, true);
            }
        }
        ui_draw_footer(f, UI_FOOTER_BACK, "BACK", false);
        if (!screen_show()) fail_and_restart();
        if (!ui_wait(&e, esp_timer_get_time() + 60000000)) return;
        if (e.type == IN_BOTH || (e.type == IN_TAP && e.y >= UI_FOOT_Y)) return;
    }
}

/* ---- Set time ---- */

enum { F_YEAR, F_MONTH, F_DAY, F_HOUR, F_MINUTE, FIELDS };
static const int field_x[FIELDS] = {20, 94, 144, 57, 107};
static const int field_y[FIELDS] = {36, 36, 36, 76, 76};
static const int field_w[FIELDS] = {60, 36, 36, 36, 36};
#define FIELD_H 30
#define TIME_BTN_Y 118
#define TIME_BTN_H 40

static void field_adjust(int v[FIELDS], int field, int delta)
{
    static const int lo[FIELDS] = {2024, 1, 1, 0, 0}, hi[FIELDS] = {2099, 12, 31, 23, 59};
    const int max = field == F_DAY ? clock_days_in_month(v[F_YEAR], v[F_MONTH]) : hi[field];
    const int span = max - lo[field] + 1;
    v[field] = lo[field] + ((v[field] - lo[field] + delta) % span + span) % span;
    const int dim = clock_days_in_month(v[F_YEAR], v[F_MONTH]);
    if (v[F_DAY] > dim) v[F_DAY] = dim;
}

static void draw_field(uint8_t *f, int field, const int v[FIELDS], bool selected)
{
    char text[8];
    snprintf(text, sizeof(text), field == F_YEAR ? "%04d" : "%02d", v[field]);
    const int x = field_x[field], y = field_y[field], w = field_w[field];
    draw_rect(f, x, y, w, FIELD_H, true);
    if (!selected) draw_rect(f, x + 2, y + 2, w - 4, FIELD_H - 4, false);
    draw_text(f, x + (w - draw_text_width(text, 2)) / 2, y + (FIELD_H - 14) / 2, text, 2, !selected);
}

static void set_time(void)
{
    struct tm now = {.tm_year = 126, .tm_mon = 0, .tm_mday = 1, .tm_hour = 12};
    clock_get(&now);
    int v[FIELDS] = {now.tm_year + 1900, now.tm_mon + 1, now.tm_mday, now.tm_hour, now.tm_min};
    int field = F_HOUR;
    screen_set_mode(DISPLAY_STANDARD);
    for (bool redraw = true;;) {
        if (redraw && !input_pending()) { /* handle presses that piled up behind the last refresh first */
            uint8_t *f = screen_frame();
            draw_fill(f, false);
            ui_draw_header(f, "SET TIME");
            for (int i = 0; i < FIELDS; ++i) draw_field(f, i, v, i == field);
            draw_text(f, 82, field_y[F_MONTH] + 8, "-", 2, true);
            draw_text(f, 132, field_y[F_DAY] + 8, "-", 2, true);
            draw_text(f, 96, field_y[F_HOUR] + 8, ":", 2, true);
            ui_draw_button(f, 8, TIME_BTN_Y, 88, TIME_BTN_H, "", true);
            ui_draw_button(f, 104, TIME_BTN_Y, 88, TIME_BTN_H, "", true);
            draw_rect(f, 40, TIME_BTN_Y + 18, 24, 4, false);              /* minus */
            draw_rect(f, 136, TIME_BTN_Y + 18, 24, 4, false);             /* plus */
            draw_rect(f, 146, TIME_BTN_Y + 8, 4, 24, false);
            ui_draw_button(f, 4, UI_FOOT_Y + 3, 100, 26, "< BACK", false);
            ui_draw_button(f, 108, UI_FOOT_Y + 3, 88, 26, "SAVE", true);
            if (!screen_show()) fail_and_restart();
            redraw = false;
        }
        input_event_t e;
        if (!ui_wait(&e, esp_timer_get_time() + 120000000)) return;
        static const int swipe[FIELDS] = {5, 3, 7, 6, 10};
        bool save = false;
        switch (e.type) {
        case IN_BOOT: case IN_BOOT_HOLD: field_adjust(v, field, 1); redraw = true; break;
        case IN_PWR: field = (field + 1) % FIELDS; redraw = true; break;
        case IN_PWR_HOLD: save = true; break;
        case IN_BOTH: case IN_TOUCH_HOLD: case IN_SWIPE_RIGHT: return;
        case IN_SWIPE_UP: field_adjust(v, field, swipe[field]); redraw = true; break;
        case IN_SWIPE_DOWN: field_adjust(v, field, -swipe[field]); redraw = true; break;
        case IN_TAP:
            if (e.y >= UI_FOOT_Y) { if (e.x < 106) return; save = true; break; }
            if (e.y >= TIME_BTN_Y && e.y < TIME_BTN_Y + TIME_BTN_H) { field_adjust(v, field, e.x < 100 ? -1 : 1); redraw = true; break; }
            for (int i = 0; i < FIELDS; ++i)
                if (e.x >= field_x[i] - 6 && e.x < field_x[i] + field_w[i] + 6 && e.y >= field_y[i] - 4 && e.y < field_y[i] + FIELD_H + 4) {
                    field = i; redraw = true;
                }
            break;
        default: break;
        }
        if (save) {
            const struct tm when = {.tm_year = v[F_YEAR] - 1900, .tm_mon = v[F_MONTH] - 1, .tm_mday = v[F_DAY], .tm_hour = v[F_HOUR], .tm_min = v[F_MINUTE]};
            if (!clock_set(&when) && !ui_notice("CLOCK ERROR", "THE CLOCK CHIP DID NOT", "ANSWER", 10000)) fail_and_restart();
            return;
        }
    }
}

/* Which photos the frame shows: a tick for each photo on the card. */
static void pick_frame_photos(void)
{
    file_list_t photos = {0}, left_out = {0};
    if (!load_photos(&photos, false) || !photos.count || !storage_frame_excluded(&left_out)) {
        storage_free(&photos); storage_free(&left_out);
        if (!ui_notice("NO PHOTOS", "PUT JPG OR PNG IN /PHOTOS", "ON THE SD CARD", 10000)) fail_and_restart();
        return;
    }
    const unsigned count = (unsigned)photos.count + 2;
    ui_entry_t *entries = calloc(count, sizeof(*entries));
    bool *in_frame = calloc(photos.count, sizeof(bool));
    if (!entries || !in_frame) { free(entries); free(in_frame); storage_free(&photos); storage_free(&left_out); return; }
    entries[0] = (ui_entry_t)UI_GO("ALL IN", UI_ICON_NONE);
    entries[1] = (ui_entry_t)UI_GO("ALL OUT", UI_ICON_NONE);
    for (size_t i = 0; i < photos.count; ++i) {
        in_frame[i] = storage_find(&left_out, photos.names[i]) < 0;
        entries[i + 2] = (ui_entry_t)UI_SWITCH(photos.names[i], in_frame[i]);
    }
    storage_free(&left_out);
    unsigned selected = 2;
    bool changed = false, idle = false;
    for (;;) {
        const int choice = ui_list("FRAME PHOTOS", entries, count, &selected, UI_FOOTER_BACK, "BACK", settings_get()->awake_seconds * 1000);
        if (choice == UI_FAILED) fail_and_restart();
        if (choice < 0) { idle = choice == UI_TIMEOUT; break; }
        changed = true;
        if (choice < 2) for (size_t i = 0; i < photos.count; ++i) in_frame[i] = entries[i + 2].on = choice == 0;
        else in_frame[choice - 2] = entries[choice].on = !entries[choice].on;
    }
    if (changed && !storage_frame_save(&photos, in_frame) &&
        !ui_notice("CANNOT SAVE", "THE SD CARD IS READ ONLY", "OR FULL", 10000)) fail_and_restart();
    free(entries); free(in_frame); storage_free(&photos);
    if (idle) idle_sleep();
}

static void frame_menu(void)
{
    unsigned selected = 0;
    for (;;) {
        settings_t s = *settings_get();
        char slide[12], photos_text[16];
        slideshow_text(slide, sizeof(slide), s.slideshow_minutes);
        file_list_t all = {0};
        size_t in_frame = 0, total = 0;
        if (load_photos(&all, false)) { total = all.count; storage_frame_filter(&all); in_frame = all.count; }
        storage_free(&all);
        snprintf(photos_text, sizeof(photos_text), "%u/%u", (unsigned)in_frame, (unsigned)total);
        const ui_entry_t entries[] = {
            UI_GO("SHOW PHOTOS", UI_ICON_FRAME),
            UI_ROW("SLIDES", slide),
            UI_ROW("PHOTOS", photos_text),
            UI_SWITCH("STATUS BAR", s.photo_status),
        };
        const int choice = ui_list("PHOTO FRAME", entries, 4, &selected, UI_FOOTER_BACK, "BACK", s.awake_seconds * 1000);
        if (choice == UI_FAILED) fail_and_restart();
        if (choice == UI_TIMEOUT) idle_sleep();
        if (choice < 0) return;
        switch (choice) {
        case 0: idle_sleep(); /* SHOW PHOTOS: the frame shows its photo and sleeps right away */
        case 1: {
            size_t i = 0;
            while (i < sizeof(slideshow_steps) / sizeof(slideshow_steps[0]) && slideshow_steps[i] != s.slideshow_minutes) ++i;
            s.slideshow_minutes = slideshow_steps[(i + 1) % (sizeof(slideshow_steps) / sizeof(slideshow_steps[0]))];
            settings_save(&s);
            break;
        }
        case 2: pick_frame_photos(); break;
        case 3: s.photo_status = !s.photo_status; settings_save(&s); break;
        }
    }
}

static void settings_menu(void)
{
    unsigned selected = 1;
    for (;;) {
        settings_t s = *settings_get();
        char awake[8], sound[8], clock_text[8] = "NOT SET";
        struct tm now;
        if (clock_get(&now)) snprintf(clock_text, sizeof(clock_text), "%02d:%02d", now.tm_hour, now.tm_min);
        snprintf(awake, sizeof(awake), "%u S", s.awake_seconds);
        if (s.sound) snprintf(sound, sizeof(sound), "%u/%u", s.sound, SETTINGS_SOUND_MAX);
        else snprintf(sound, sizeof(sound), "OFF");
        const ui_entry_t entries[] = {
            UI_SECTION("PICTURE"),
            UI_ROW("PHOTO", s.photo_gray ? "GRAYS" : "B&W"),
            UI_ROW("FIT", s.photo_whole ? "WHOLE" : "FILL"),
            UI_ROW("VIDEO", s.video_dither ? "B&W" : "GRAYS"),
            UI_SECTION("SYSTEM"),
            UI_ROW("SOUND", sound),
            UI_ROW("SLEEP", awake),
            UI_SWITCH("TOUCH WAKE", s.touch_wake),
            UI_SECTION("TOOLS"),
            UI_ROW("TIME", clock_text),
            UI_GO("TOUCH TEST", UI_ICON_NONE),
        };
        const unsigned count = sizeof(entries) / sizeof(entries[0]);
        const int choice = ui_list("SETTINGS", entries, count, &selected, UI_FOOTER_BACK, "BACK", s.awake_seconds * 1000);
        if (choice == UI_FAILED) fail_and_restart();
        if (choice == UI_TIMEOUT) idle_sleep();
        if (choice < 0) return;
        switch (choice) {
        case 1: s.photo_gray = !s.photo_gray; break;
        case 2: s.photo_whole = !s.photo_whole; break;
        case 3: s.video_dither = !s.video_dither; break;
        case 5: s.sound = (uint8_t)((s.sound + 1) % (SETTINGS_SOUND_MAX + 1)); break;
        case 6: {
            size_t i = 0;
            while (i < sizeof(awake_steps) && awake_steps[i] != s.awake_seconds) ++i;
            s.awake_seconds = awake_steps[(i + 1) % sizeof(awake_steps)];
            break;
        }
        case 7: s.touch_wake = !s.touch_wake; break;
        case 9: set_time(); continue;
        case 10: touch_test(); continue;
        }
        settings_save(&s);
    }
}

/* ---- Home ---- */

static void home(void)
{
    unsigned selected = 0;
    for (;;) {
        static const ui_entry_t items[] = {
            UI_GO("PHOTO FRAME", UI_ICON_FRAME),
            UI_GO("PHOTOS", UI_ICON_PHOTOS),
            UI_GO("VIDEOS", UI_ICON_VIDEO),
            UI_GO("SETTINGS", UI_ICON_SETTINGS),
        };
        ui_show_status(true);
        const int choice = ui_list("INKFRAME", items, 4, &selected, UI_FOOTER_DANGER, "TURN OFF",
                                   settings_get()->awake_seconds * 1000);
        ui_show_status(false);
        input_wait_release();
        switch (choice) {
        case UI_FAILED: fail_and_restart(); break;
        case UI_TIMEOUT: case UI_BACK:
            /* Idle in the menu: become a photo frame again. */
            photo_frame(STEP_SHOW, choice == UI_TIMEOUT);
            break;
        case 0: frame_menu(); break;
        case 1: choose_photo(); break;
        case 2: {
            bool idle = false;
            if (!video_player_select(&idle)) fail_and_restart();
            if (idle) idle_sleep();
            break;
        }
        case 3: settings_menu(); break;
        case UI_FOOTER: power_off(); break;
        }
    }
}

/* A button woke the board. Both buttons are the shortcut to the menu, but the second one often lands
 * after the chip woke, and input only reports a pair that is pressed while it runs. So watch the
 * buttons for a moment: true if both are down together, false as soon as both are up. */
extern uint32_t inkframe_wake_both; /* rtc_wake_stub_buttons.c */

static bool both_buttons_on_wake(void)
{
    for (int64_t end = esp_timer_get_time() + 400000; esp_timer_get_time() < end; vTaskDelay(pdMS_TO_TICKS(10))) {
        const bool boot = gpio_get_level(WS154_BTN_BOOT) == 0, pwr = gpio_get_level(WS154_BTN_PWR) == 0;
        if (boot && pwr) return true;
        if (!boot && !pwr) return false;
    }
    return false;
}

void app_main(void)
{
    settings_load();
    board_wake_t wake = board_init(true);
    if (rtc.magic != RTC_MAGIC) memset(&rtc, 0, sizeof(rtc));
    rtc.current[sizeof(rtc.current) - 1] = 0;
    clock_init();
    esp_err_t error = input_start();
    if (!error) error = touch_start();
    if (error) ESP_LOGE(TAG, "input: %s", esp_err_to_name(error));
    if ((wake == WAKE_BOOT || wake == WAKE_PWR) && (inkframe_wake_both || both_buttons_on_wake())) wake = WAKE_BOTH;
    ESP_LOGI(TAG, "wake %d, both seen by stub %u", wake, (unsigned)inkframe_wake_both);
    if (wake == WAKE_BOTH) input_wait_release(); /* the menu opens; the photo on the panel stays until then */
    switch (wake) {
    case WAKE_TIMER: photo_frame(STEP_NEXT, true); break;
    case WAKE_BOOT: photo_frame(STEP_NEXT, false); break;
    case WAKE_PWR: photo_frame(STEP_PREV, false); break;
    case WAKE_TOUCH: photo_frame(STEP_NONE, false); break;
    default: break;
    }
    home();
}
