#include "photo.h"
#include "draw.h"
#include "image.h"
#include "screen.h"
#include "settings.h"
#include "storage.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include <stdio.h>
#include <string.h>

static const char *TAG = "photo";
static uint8_t gray_image[IMAGE_GRAY_BYTES]; /* must outlive the presenter's use of it */

static size_t file_read(void *ctx, uint8_t *buf, size_t len)
{
    FILE *f = ctx;
    if (!buf) return fseek(f, (long)len, SEEK_CUR) ? 0 : len;
    return fread(buf, 1, len, f);
}

static photo_result_t show_error(const char *name, const char *why)
{
    char line[40];
    draw_fit(line, sizeof(line), name, 32);
    return screen_message("CANNOT SHOW", line, why, "BOOT: NEXT  PWR: BACK") ? PHOTO_FILE_ERROR : PHOTO_PANEL_ERROR;
}

photo_result_t photo_show(const char *name)
{
    const settings_t *s = settings_get();
    char path[STORAGE_PATH_BYTES];
    if (!storage_path(path, sizeof(path), STORAGE_PHOTOS, name)) return show_error(name, "NAME TOO LONG");
    const int64_t t0 = esp_timer_get_time();
    FILE *f = fopen(path, "rb");
    if (!f) return show_error(name, "CANNOT OPEN FILE");
    uint8_t *head = heap_caps_malloc(IMAGE_HEAD_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *gray = heap_caps_malloc(IMAGE_PIXELS, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    image_status_t status = IMAGE_NO_MEMORY;
    unsigned orientation = 1, w = 0, h = 0;
    if (head && gray) {
        const size_t n = fread(head, 1, IMAGE_HEAD_BYTES, f);
        orientation = image_exif_orientation(head, n);
        status = fseek(f, 0, SEEK_SET) ? IMAGE_BAD
                                       : image_decode_jpeg(file_read, f, orientation, s->photo_whole, gray, &w, &h);
    }
    fclose(f);
    heap_caps_free(head);
    if (status != IMAGE_OK) {
        heap_caps_free(gray);
        ESP_LOGW(TAG, "PHOTO_FAILED,%s,%s", name, image_status_text(status));
        return show_error(name, image_status_text(status));
    }
    image_enhance(gray);
    uint8_t *frame = screen_frame();
    if (s->photo_gray) {
        image_dither_gray(gray, gray_image, IMAGE_DARK_GRAY, IMAGE_LIGHT_GRAY);
        memset(frame, 0x00, SSD1681_FRAME_BYTES); /* grayscale mode drives the picture from the gray image */
        screen_set_gray(gray_image, GAME_VIEW_FULL);
        screen_set_mode(DISPLAY_GRAYSCALE);
    } else {
        image_dither_bw(gray, frame);
        screen_set_mode(DISPLAY_STANDARD);
    }
    heap_caps_free(gray);
    const int64_t t1 = esp_timer_get_time();
    const bool ok = screen_show_clean();
    ESP_LOGI(TAG, "PHOTO_SHOWN,%s,size,%ux%u,orientation,%u,gray,%d,decode_ms,%lld,refresh_ms,%lld", name, w, h,
             orientation, s->photo_gray, (long long)(t1 - t0) / 1000, (long long)(esp_timer_get_time() - t1) / 1000);
    return ok ? PHOTO_OK : PHOTO_PANEL_ERROR;
}
