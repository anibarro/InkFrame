#include "settings.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

#define VERSION 3 /* 1 had no sound level and 2 no status bar; both still load, with the defaults */

static settings_t current = {
    .slideshow_minutes = 0, .photo_gray = false, .photo_whole = false, .touch_wake = false,
    .video_dither = false, .awake_seconds = 20, .sound = 3, .photo_status = false,
};

typedef struct {
    uint8_t version;
    uint8_t photo_gray, photo_whole, touch_wake, video_dither, awake_seconds;
    uint16_t slideshow_minutes;
    uint8_t sound;
    uint8_t photo_status;
} stored_t;

/* The size version 1 stored: everything up to the sound level. */
#define STORED_V1_BYTES 8

float settings_sound_db(uint8_t sound)
{
    return -6.0f * (float)(SETTINGS_SOUND_MAX - (sound ? sound : 1));
}

void settings_load(void)
{
    esp_err_t error = nvs_flash_init();
    if (error == ESP_ERR_NVS_NO_FREE_PAGES || error == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        /* Only settings live here, so a fresh partition loses nothing that matters. */
        nvs_flash_erase();
        error = nvs_flash_init();
    }
    nvs_handle_t nvs;
    if (error || nvs_open("inkframe", NVS_READONLY, &nvs)) return;
    stored_t s = {0};
    size_t size = sizeof(s);
    const bool read = nvs_get_blob(nvs, "settings", &s, &size) == ESP_OK;
    const bool v3 = read && size == sizeof(s) && s.version == VERSION;
    const bool v2 = read && size == sizeof(s) && s.version == 2;
    const bool v1 = read && size == STORED_V1_BYTES && s.version == 1;
    if (v3 || v2 || v1) {
        current = (settings_t){
            .slideshow_minutes = s.slideshow_minutes, .photo_gray = s.photo_gray, .photo_whole = s.photo_whole,
            .touch_wake = s.touch_wake, .video_dither = s.video_dither,
            .awake_seconds = s.awake_seconds >= 5 ? s.awake_seconds : 20,
            .sound = (v3 || v2) && s.sound <= SETTINGS_SOUND_MAX ? s.sound : current.sound,
            .photo_status = v3 && s.photo_status,
        };
    }
    nvs_close(nvs);
}

const settings_t *settings_get(void) { return &current; }

void settings_save(const settings_t *settings)
{
    current = *settings;
    const stored_t s = {
        .version = VERSION, .photo_gray = settings->photo_gray, .photo_whole = settings->photo_whole,
        .touch_wake = settings->touch_wake, .video_dither = settings->video_dither,
        .awake_seconds = settings->awake_seconds, .slideshow_minutes = settings->slideshow_minutes,
        .sound = settings->sound, .photo_status = settings->photo_status,
    };
    nvs_handle_t nvs;
    if (nvs_open("inkframe", NVS_READWRITE, &nvs)) return;
    if (nvs_set_blob(nvs, "settings", &s, sizeof(s)) == ESP_OK) nvs_commit(nvs);
    else ESP_LOGW("settings", "could not save");
    nvs_close(nvs);
}
