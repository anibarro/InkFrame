#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint16_t slideshow_minutes; /* 0: change photos only on a button press */
    bool photo_gray;            /* four panel shades instead of black and white */
    bool photo_whole;           /* letterbox the whole photo instead of filling the screen */
    bool touch_wake;            /* keep the touch controller powered in deep sleep */
    bool video_dither;          /* 2-bit videos as a dither pattern instead of panel grays */
    uint8_t awake_seconds;      /* idle time before deep sleep */
    uint8_t sound;              /* video sound: 0 off, 1..SETTINGS_SOUND_MAX louder */
    bool photo_status;          /* a bar with the time and battery level across the top of the photo frame */
} settings_t;

#define SETTINGS_SOUND_MAX 5
/* Codec level in dB for a sound setting of 1..SETTINGS_SOUND_MAX: 6 dB a step, the loudest at unity. */
float settings_sound_db(uint8_t sound);

void settings_load(void);
const settings_t *settings_get(void);
void settings_save(const settings_t *settings);
