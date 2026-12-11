#include "storage.h"
#include "ws154_pins.h"
#include "driver/sdmmc_host.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static const char *TAG = "storage";
static sdmmc_card_t *card;

esp_err_t storage_mount(void)
{
    if (card) return ESP_OK;
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = SDMMC_FREQ_DEFAULT;
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 1; slot.clk = WS154_SD_CLK; slot.cmd = WS154_SD_CMD; slot.d0 = WS154_SD_D0;
    const esp_vfs_fat_sdmmc_mount_config_t mount = {.format_if_mount_failed = false, .max_files = 3};
    esp_err_t error = esp_vfs_fat_sdmmc_mount(STORAGE_ROOT, &host, &slot, &mount, &card);
    if (error) { card = NULL; ESP_LOGE(TAG, "SD_MOUNT_FAILED,%s", esp_err_to_name(error)); }
    return error;
}

void storage_unmount(void)
{
    if (!card) return;
    if (esp_vfs_fat_sdcard_unmount(STORAGE_ROOT, card) == ESP_OK) card = NULL;
}

static int compare(const void *a, const void *b) { return strcasecmp(a, b); }

bool storage_list(const char *dir, const char *const *exts, size_t ext_count, file_list_t *out)
{
    *out = (file_list_t){0};
    DIR *d = opendir(dir);
    if (!d) return false;
    out->names = heap_caps_calloc(STORAGE_MAX_FILES, STORAGE_NAME_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!out->names) { closedir(d); return false; }
    struct dirent *item;
    while ((item = readdir(d))) {
        const char *name = item->d_name, *ext = strrchr(name, '.');
        /* Skip hidden files, including the "._" copies macOS leaves on cards. */
        if (name[0] == '.' || !ext || strlen(name) >= STORAGE_NAME_BYTES) continue;
        bool wanted = false;
        for (size_t i = 0; i < ext_count && !wanted; ++i) wanted = !strcasecmp(ext, exts[i]);
        if (!wanted) continue;
        if (out->count == STORAGE_MAX_FILES) { out->truncated = true; break; }
        strcpy(out->names[out->count++], name);
    }
    closedir(d);
    qsort(out->names, out->count, STORAGE_NAME_BYTES, compare);
    return true;
}

void storage_free(file_list_t *list)
{
    heap_caps_free(list->names);
    *list = (file_list_t){0};
}

int storage_find(const file_list_t *list, const char *name)
{
    for (size_t i = 0; i < list->count; ++i) if (!strcmp(list->names[i], name)) return (int)i;
    return -1;
}

bool storage_path(char *out, size_t size, const char *dir, const char *name)
{
    const int n = snprintf(out, size, "%s/%s", dir, name);
    return n > 0 && (size_t)n < size;
}

bool storage_frame_excluded(file_list_t *out)
{
    *out = (file_list_t){0};
    out->names = heap_caps_calloc(STORAGE_MAX_FILES, STORAGE_NAME_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!out->names) return false;
    FILE *file = fopen(STORAGE_FRAME_FILE, "r");
    if (!file) return true;
    char line[STORAGE_NAME_BYTES + 8];
    while (out->count < STORAGE_MAX_FILES && fgets(line, sizeof(line), file)) {
        line[strcspn(line, "\r\n")] = 0;
        if (line[0] && strlen(line) < STORAGE_NAME_BYTES) strcpy(out->names[out->count++], line);
    }
    fclose(file);
    return true;
}

bool storage_frame_save(const file_list_t *photos, const bool *in_frame)
{
    FILE *file = fopen(STORAGE_FRAME_FILE, "w");
    if (!file) return false;
    bool ok = true;
    for (size_t i = 0; i < photos->count && ok; ++i)
        if (!in_frame[i]) ok = fprintf(file, "%s\n", photos->names[i]) > 0;
    return fclose(file) == 0 && ok;
}

void storage_frame_filter(file_list_t *photos)
{
    file_list_t left_out;
    if (!storage_frame_excluded(&left_out)) return;
    size_t kept = 0;
    for (size_t i = 0; i < photos->count; ++i) {
        if (storage_find(&left_out, photos->names[i]) >= 0) continue;
        if (kept != i) memcpy(photos->names[kept], photos->names[i], STORAGE_NAME_BYTES);
        ++kept;
    }
    photos->count = kept;
    storage_free(&left_out);
}
