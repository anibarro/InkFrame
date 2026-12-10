#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* .ibv: a fixed 512-byte header, then one equal-sized chunk per video frame, written by
 * tools/video_convert.py. Chunk layout: u16 audio sample count, u16 reserved, the frame, then
 * (4-byte aligned, at audio_offset) that many signed 16-bit mono samples at audio_rate.
 * 2-bit frames use the game packing (four pixels per byte, leftmost in the low bits, 0 = white
 * to 3 = black); 1-bit frames are panel rows (MSB leftmost, 1 = white). Little endian. */
#define VIDEO_MAGIC "IBV1"
#define VIDEO_HEADER_BYTES 512
#define VIDEO_HEADER_FIELDS 64
#define VIDEO_WIDTH 200
#define VIDEO_MAX_HEIGHT_2BIT 180
#define VIDEO_MAX_FPS 30
#define VIDEO_AUDIO_RATE 31250u
#define VIDEO_CHUNK_MAX 32768u
#define VIDEO_TITLE_BYTES 32

typedef struct {
    uint8_t bits;
    uint16_t height, fps;
    uint32_t frames, audio_rate, chunk_bytes;
    uint16_t audio_max, audio_offset;
    uint32_t frame_bytes;
    uint32_t header_bytes;
    char title[VIDEO_TITLE_BYTES + 1];
} video_header_t;

/* Checks every field against the file size so later chunk reads cannot run past the file. */
bool video_header_parse(const uint8_t *data, size_t size, uint64_t file_size, video_header_t *out);
static inline uint64_t video_chunk_offset(const video_header_t *h, uint32_t index)
{
    return h->header_bytes + (uint64_t)index * h->chunk_bytes;
}
/* Frame and samples of one chunk; *count is clamped to what the header allows. */
const uint8_t *video_chunk_frame(const uint8_t *chunk);
const int16_t *video_chunk_audio(const video_header_t *h, const uint8_t *chunk, unsigned *count);
/* Top row on the panel for a centered frame of this height. */
static inline unsigned video_top(const video_header_t *h) { return (200u - h->height) / 2; }

/* Dithered display mode for 2-bit frames: the same 4x4 ordered pattern as the game view, for
 * `height` rows placed at panel row `top`. Returns the number of rows that differ from `previous`
 * (NULL: all rows) and writes the new 2-bit rows to `previous` when given. */
unsigned video_dither_rows(const uint8_t *packed, unsigned height, unsigned top, uint8_t *panel,
                           uint8_t *previous);
/* 1-bit frame to panel rows. Same return contract. */
unsigned video_copy_rows(const uint8_t *rows, unsigned height, unsigned top, uint8_t *panel,
                         uint8_t *previous);
/* "MM:SS" or "H:MM:SS". */
void video_format_time(char *out, size_t size, uint32_t seconds);
