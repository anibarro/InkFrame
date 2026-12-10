#pragma once
#include <stdbool.h>

typedef enum { PHOTO_OK, PHOTO_FILE_ERROR, PHOTO_PANEL_ERROR } photo_result_t;

/* Decodes /photos/<name> and shows it with a full refresh, black and white or four grays as set.
 * A file that cannot be shown leaves a message on the panel instead. */
photo_result_t photo_show(const char *name);
