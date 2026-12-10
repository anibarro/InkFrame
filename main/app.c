#include "board.h"
#include "draw.h"
#include "input.h"
#include "photo.h"
#include "screen.h"
#include "settings.h"
#include "storage.h"
#include "touch.h"
#include "ui.h"
#include "video_player.h"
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
static void sleep_now(void)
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

static bool load_photos(file_list_t *photos)
{
    *photos = (file_list_t){0};
    if (storage_mount() != ESP_OK) return false;
    if (!storage_list(STORAGE_PHOTOS, photo_exts, 3, photos)) return false;
    drop_jpeg_twins(photos);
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
    if (!load_photos(&photos) || !photos.count) {
        storage_free(&photos);
        if (sleep_at_once) sleep_with_message("NO PHOTOS", "PUT JPG OR PNG IN /PHOTOS");
        if (!ui_notice("NO PHOTOS", "PUT JPG OR PNG IN /PHOTOS", "ON THE SD CARD", 10000)) fail_and_restart();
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

static void choose_photo(void)
{
    file_list_t photos;
    if (!load_photos(&photos) || !photos.count) {
        storage_free(&photos);
        if (!ui_notice("NO PHOTOS", "PUT JPG OR PNG IN /PHOTOS", "ON THE SD CARD", 10000)) fail_and_restart();
        return;
    }
    const char **items = calloc(photos.count, sizeof(*items));
    if (!items) { storage_free(&photos); return; }
    for (size_t i = 0; i < photos.count; ++i) items[i] = photos.names[i];
    int found = rtc.magic == RTC_MAGIC ? storage_find(&photos, rtc.current) : -1;
    unsigned selected = found < 0 ? 0 : (unsigned)found;
    const int choice = ui_menu("PHOTOS", items, (unsigned)photos.count, &selected, true,
                               settings_get()->awake_seconds * 3000);
    if (choice >= 0) remember(photos.names[choice]);
    free(items);
    storage_free(&photos);
    if (choice == UI_FAILED) fail_and_restart();
    if (choice >= 0) photo_frame(STEP_SHOW, false);
}

/* ---- Settings ---- */

static const uint16_t slideshow_steps[] = {0, 1, 5, 15, 30, 60, 180, 720, 1440};
static const uint8_t awake_steps[] = {10, 20, 30, 60, 120};

static void slideshow_text(char *out, size_t size, uint16_t minutes)
{
    if (!minutes) snprintf(out, size, "SLIDESHOW: OFF");
    else if (minutes < 60) snprintf(out, size, "SLIDESHOW: %u MIN", minutes);
    else snprintf(out, size, "SLIDESHOW: %u H", minutes / 60);
}

static void touch_test(void)
{
    uint8_t *f = screen_frame();
    screen_set_mode(DISPLAY_STANDARD);
    draw_fill(f, false);
    draw_text_centered(f, 80, "TAP ANYWHERE", 2, true);
    draw_text_centered(f, 110, "BOTH BUTTONS TO LEAVE", 1, true);
    if (!screen_show()) fail_and_restart();
    for (;;) {
        input_event_t e;
        if (!ui_wait(&e, esp_timer_get_time() + 60000000)) return;
        if (e.type == IN_BOTH) return;
        const char *name = e.type == IN_TAP ? "TAP" : e.type == IN_TOUCH_HOLD ? "HOLD" : e.type == IN_SWIPE_LEFT ? "SWIPE LEFT"
                         : e.type == IN_SWIPE_RIGHT ? "SWIPE RIGHT" : e.type == IN_SWIPE_UP ? "SWIPE UP"
                         : e.type == IN_SWIPE_DOWN ? "SWIPE DOWN" : e.type == IN_BOOT ? "BOOT" : e.type == IN_PWR ? "PWR" : "HOLD BUTTON";
        char text[32];
        draw_fill(f, false);
        snprintf(text, sizeof(text), "%s", name);
        draw_text_centered(f, 20, text, 2, true);
        if (e.type == IN_TAP || e.type == IN_TOUCH_HOLD) {
            snprintf(text, sizeof(text), "X %d  Y %d", e.x, e.y);
            draw_text_centered(f, 44, text, 1, true);
            draw_rect(f, e.x - 10, e.y, 21, 1, true);
            draw_rect(f, e.x, e.y - 10, 1, 21, true);
        }
        draw_text_centered(f, 186, "BOTH BUTTONS TO LEAVE", 1, true);
        if (!screen_show()) fail_and_restart();
    }
}

static void settings_menu(void)
{
    unsigned selected = 0;
    for (;;) {
        settings_t s = *settings_get();
        char lines[8][32];
        slideshow_text(lines[0], sizeof(lines[0]), s.slideshow_minutes);
        snprintf(lines[1], sizeof(lines[1]), "PHOTOS: %s", s.photo_gray ? "4 GRAYS" : "BLACK+WHITE");
        snprintf(lines[2], sizeof(lines[2]), "FIT: %s", s.photo_whole ? "WHOLE PHOTO" : "FILL SCREEN");
        snprintf(lines[3], sizeof(lines[3]), "AWAKE: %u S", s.awake_seconds);
        snprintf(lines[4], sizeof(lines[4]), "TOUCH WAKE: %s", s.touch_wake ? "ON" : "OFF");
        snprintf(lines[5], sizeof(lines[5]), "VIDEO: %s", s.video_dither ? "DITHERED" : "4 GRAYS");
        if (s.sound) snprintf(lines[6], sizeof(lines[6]), "SOUND: %u OF %u", s.sound, SETTINGS_SOUND_MAX);
        else snprintf(lines[6], sizeof(lines[6]), "SOUND: OFF");
        snprintf(lines[7], sizeof(lines[7]), "TOUCH TEST");
        const char *items[] = {lines[0], lines[1], lines[2], lines[3], lines[4], lines[5], lines[6], lines[7], "BACK"};
        const int choice = ui_menu("SETTINGS", items, 9, &selected, true, s.awake_seconds * 3000);
        if (choice == UI_FAILED) fail_and_restart();
        if (choice < 0 || choice == 8) return;
        switch (choice) {
        case 0: {
            size_t i = 0;
            while (i < sizeof(slideshow_steps) / sizeof(slideshow_steps[0]) && slideshow_steps[i] != s.slideshow_minutes) ++i;
            s.slideshow_minutes = slideshow_steps[(i + 1) % (sizeof(slideshow_steps) / sizeof(slideshow_steps[0]))];
            break;
        }
        case 1: s.photo_gray = !s.photo_gray; break;
        case 2: s.photo_whole = !s.photo_whole; break;
        case 3: {
            size_t i = 0;
            while (i < sizeof(awake_steps) && awake_steps[i] != s.awake_seconds) ++i;
            s.awake_seconds = awake_steps[(i + 1) % sizeof(awake_steps)];
            break;
        }
        case 4: s.touch_wake = !s.touch_wake; break;
        case 5: s.video_dither = !s.video_dither; break;
        case 6: s.sound = (uint8_t)((s.sound + 1) % (SETTINGS_SOUND_MAX + 1)); break;
        case 7: touch_test(); continue;
        }
        settings_save(&s);
    }
}

/* ---- Home ---- */

static void home(void)
{
    unsigned selected = 0;
    for (;;) {
        static const char *const items[] = {"PHOTO FRAME", "PHOTOS", "VIDEOS", "SETTINGS", "TURN OFF"};
        const int choice = ui_menu("INKFRAME", items, 5, &selected, false, settings_get()->awake_seconds * 3000);
        input_wait_release();
        switch (choice) {
        case UI_FAILED: fail_and_restart(); break;
        case UI_TIMEOUT: case UI_BACK: case 0:
            /* Idle in the menu: become a photo frame again. */
            photo_frame(STEP_SHOW, choice == UI_TIMEOUT);
            break;
        case 1: choose_photo(); break;
        case 2: if (!video_player_select()) fail_and_restart(); break;
        case 3: settings_menu(); break;
        case 4: sleep_with_message("OFF", "PHOTOS AND SLIDESHOW PAUSED");
        }
    }
}

void app_main(void)
{
    settings_load();
    const board_wake_t wake = board_init(true);
    if (rtc.magic != RTC_MAGIC) memset(&rtc, 0, sizeof(rtc));
    rtc.current[sizeof(rtc.current) - 1] = 0;
    esp_err_t error = input_start();
    if (!error) error = touch_start();
    if (error) ESP_LOGE(TAG, "input: %s", esp_err_to_name(error));
    switch (wake) {
    case WAKE_TIMER: photo_frame(STEP_NEXT, true); break;
    case WAKE_BOOT: photo_frame(STEP_NEXT, false); break;
    case WAKE_PWR: photo_frame(STEP_PREV, false); break;
    case WAKE_TOUCH: photo_frame(STEP_NONE, false); break;
    default: break;
    }
    home();
}
