#include "settings.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

#define VERSION 1

static settings_t current = {
    .slideshow_minutes = 0, .photo_gray = false, .photo_whole = false, .touch_wake = false,
    .video_dither = false, .awake_seconds = 20,
};

typedef struct {
    uint8_t version;
    uint8_t photo_gray, photo_whole, touch_wake, video_dither, awake_seconds;
    uint16_t slideshow_minutes;
} stored_t;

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
    stored_t s;
    size_t size = sizeof(s);
    if (nvs_get_blob(nvs, "settings", &s, &size) == ESP_OK && size == sizeof(s) && s.version == VERSION) {
        current = (settings_t){
            .slideshow_minutes = s.slideshow_minutes, .photo_gray = s.photo_gray, .photo_whole = s.photo_whole,
            .touch_wake = s.touch_wake, .video_dither = s.video_dither,
            .awake_seconds = s.awake_seconds >= 5 ? s.awake_seconds : 20,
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
    };
    nvs_handle_t nvs;
    if (nvs_open("inkframe", NVS_READWRITE, &nvs)) return;
    if (nvs_set_blob(nvs, "settings", &s, sizeof(s)) == ESP_OK) nvs_commit(nvs);
    else ESP_LOGW("settings", "could not save");
    nvs_close(nvs);
}
