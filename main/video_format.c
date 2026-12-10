#include "video_format.h"
#include <string.h>

static uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t u32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

bool video_header_parse(const uint8_t *d, size_t size, uint64_t file_size, video_header_t *h)
{
    if (!d || !h || size < VIDEO_HEADER_FIELDS || memcmp(d, VIDEO_MAGIC, 4)) return false;
    memset(h, 0, sizeof(*h));
    h->header_bytes = u16(d + 4);
    h->bits = d[6];
    const unsigned width = u16(d + 8);
    h->height = u16(d + 10);
    h->fps = u16(d + 12);
    const unsigned fps_den = u16(d + 14);
    h->frames = u32(d + 16);
    h->audio_rate = u32(d + 20);
    h->chunk_bytes = u32(d + 24);
    h->audio_max = u16(d + 28);
    h->audio_offset = u16(d + 30);
    memcpy(h->title, d + 32, VIDEO_TITLE_BYTES);
    h->title[VIDEO_TITLE_BYTES] = 0;
    if (h->header_bytes < VIDEO_HEADER_FIELDS || h->header_bytes > 4096) return false;
    if (width != VIDEO_WIDTH || fps_den != 1 || h->fps < 1 || h->fps > VIDEO_MAX_FPS || !h->frames) return false;
    if (h->bits != 1 && h->bits != 2) return false;
    if (h->height < 8 || h->height > (h->bits == 2 ? VIDEO_MAX_HEIGHT_2BIT : 200u) || (h->height & 1)) return false;
    h->frame_bytes = (uint32_t)VIDEO_WIDTH * h->height * h->bits / 8;
    if (h->audio_rate) {
        if (h->audio_rate != VIDEO_AUDIO_RATE || !h->audio_max || (h->audio_offset & 3) ||
            h->audio_offset < 4 + h->frame_bytes ||
            (uint64_t)h->audio_offset + 2u * h->audio_max > h->chunk_bytes) return false;
    } else if (h->chunk_bytes < 4 + h->frame_bytes) return false;
    if (h->chunk_bytes > VIDEO_CHUNK_MAX) return false;
    if (video_chunk_offset(h, h->frames) > file_size) return false;
    for (char *c = h->title; *c; ++c) if ((unsigned char)*c < 32 || (unsigned char)*c > 126) *c = '-';
    return true;
}

const uint8_t *video_chunk_frame(const uint8_t *chunk) { return chunk + 4; }

const int16_t *video_chunk_audio(const video_header_t *h, const uint8_t *chunk, unsigned *count)
{
    unsigned n = h->audio_rate ? u16(chunk) : 0;
    if (n > h->audio_max) n = h->audio_max;
    *count = n;
    return n ? (const int16_t *)(const void *)(chunk + h->audio_offset) : NULL;
}

unsigned video_dither_rows(const uint8_t *packed, unsigned height, unsigned top, uint8_t *panel, uint8_t *previous)
{
    /* Same table as game_view_convert_fast: shade 0 white .. 3 black, thresholds 0/5/11/16. */
    static uint8_t lookup[4][256];
    static bool ready;
    if (!ready) {
        static const uint8_t bayer[4][4] = {{0,8,2,10},{12,4,14,6},{3,11,1,9},{15,7,13,5}};
        static const uint8_t thresholds[4] = {0,5,11,16};
        for (unsigned y = 0; y < 4; ++y)
            for (unsigned byte = 0; byte < 256; ++byte) {
                unsigned nibble = 0;
                for (unsigned x = 0; x < 4; ++x)
                    if (bayer[y][x] >= thresholds[(byte >> (x * 2)) & 3]) nibble |= 8u >> x;
                lookup[y][byte] = (uint8_t)nibble;
            }
        ready = true;
    }
    unsigned rows = 0;
    for (unsigned y = 0; y < height; ++y) {
        const uint8_t *line = packed + y * 50;
        if (previous) {
            if (!memcmp(previous + y * 50, line, 50)) continue;
            memcpy(previous + y * 50, line, 50);
        }
        ++rows;
        const uint8_t *map = lookup[y & 3];
        uint8_t *dst = panel + (y + top) * 25;
        for (unsigned x = 0; x < 25; ++x) dst[x] = (uint8_t)((map[line[2 * x]] << 4) | map[line[2 * x + 1]]);
    }
    return rows;
}

unsigned video_copy_rows(const uint8_t *rows_in, unsigned height, unsigned top, uint8_t *panel, uint8_t *previous)
{
    unsigned rows = 0;
    for (unsigned y = 0; y < height; ++y) {
        const uint8_t *line = rows_in + y * 25;
        if (previous) {
            if (!memcmp(previous + y * 25, line, 25)) continue;
            memcpy(previous + y * 25, line, 25);
        }
        ++rows;
        memcpy(panel + (y + top) * 25, line, 25);
    }
    return rows;
}

void video_format_time(char *out, size_t size, uint32_t s)
{
    if (!size) return;
    unsigned h = s / 3600, m = s / 60 % 60, sec = s % 60;
    char text[16];
    char *p = text;
    if (h) *p++ = (char)('0' + h % 10), *p++ = ':';
    *p++ = (char)('0' + m / 10); *p++ = (char)('0' + m % 10); *p++ = ':';
    *p++ = (char)('0' + sec / 10); *p++ = (char)('0' + sec % 10); *p = 0;
    strncpy(out, text, size - 1);
    out[size - 1] = 0;
}
