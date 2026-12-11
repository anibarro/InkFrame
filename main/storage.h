#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#define STORAGE_ROOT "/sdcard"
#define STORAGE_PHOTOS STORAGE_ROOT "/photos"
#define STORAGE_VIDEOS STORAGE_ROOT "/videos"
#define STORAGE_NAME_BYTES 128
#define STORAGE_PATH_BYTES (STORAGE_NAME_BYTES + 24)
#define STORAGE_MAX_FILES 1000

/* Sorted file names of one folder, case-insensitively by name. */
typedef struct {
    char (*names)[STORAGE_NAME_BYTES];
    size_t count;
    bool truncated;
} file_list_t;

esp_err_t storage_mount(void);
void storage_unmount(void);
/* Files in dir whose extension (with the dot) is one of exts; false if the folder cannot be read. */
bool storage_list(const char *dir, const char *const *exts, size_t ext_count, file_list_t *out);
void storage_free(file_list_t *list);
/* Index of name in list, or -1. */
int storage_find(const file_list_t *list, const char *name);
bool storage_path(char *out, size_t size, const char *dir, const char *name);

/* Photos left out of the photo frame: one file name per line in this file at the root of the card, so the
 * choice travels with the photos. A photo that is not listed is in the frame. */
#define STORAGE_FRAME_FILE STORAGE_ROOT "/inkframe.txt"
/* Fills `out` with the left-out names (an empty list when there is no file). False if out of memory. */
bool storage_frame_excluded(file_list_t *out);
/* Writes the file: every name in `photos` whose entry in `in_frame` is false. False if it cannot be written. */
bool storage_frame_save(const file_list_t *photos, const bool *in_frame);
/* Removes the left-out photos from `photos` (the whole list when the file is missing). */
void storage_frame_filter(file_list_t *photos);
