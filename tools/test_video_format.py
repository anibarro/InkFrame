#!/usr/bin/env python3
"""The .ibv format: files written by tools/video_convert.py parse in the firmware's reader, bad
headers are refused, and the dithered 2-bit path matches the game's own conversion."""
import struct
import sys
import tempfile
from pathlib import Path

try:
    import numpy as np
except ImportError:
    print('SKIP: numpy is not installed (needed by tools/video_convert.py)')
    sys.exit(0)
sys.path.insert(0, str(Path(__file__).resolve().parent))
from host_build import run
import video_convert as vc

CODE = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "video_format.h"
#include "game_view.h"

static uint8_t *load(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb"); assert(f);
    fseek(f, 0, SEEK_END); *size = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *data = malloc(*size); assert(fread(data, 1, *size, f) == *size); fclose(f);
    return data;
}

static void file_tests(const char *path, unsigned bits, unsigned height, bool audio) {
    size_t size; uint8_t *file = load(path, &size);
    video_header_t h;
    assert(video_header_parse(file, size, size, &h));
    assert(h.bits == bits && h.height == height && h.fps == 25 && h.frames == 7);
    assert(h.frame_bytes == 200u * height * bits / 8);
    assert(!strcmp(h.title, "test clip"));
    assert(h.chunk_bytes % 512 == 0 && size == video_chunk_offset(&h, h.frames));
    assert(video_top(&h) == (200 - height) / 2);
    for (unsigned k = 0; k < h.frames; ++k) {
        const uint8_t *chunk = file + video_chunk_offset(&h, k);
        const uint8_t *frame = video_chunk_frame(chunk);
        /* The test frames carry their index in the first byte and a ramp after it. */
        assert(frame[0] == k);
        for (unsigned i = 1; i < 16; ++i) assert(frame[i] == (uint8_t)(i * 7 + k));
        unsigned count; const int16_t *samples = video_chunk_audio(&h, chunk, &count);
        if (!audio) { assert(!count && !samples && !h.audio_rate); continue; }
        assert(h.audio_rate == 31250 && count > 1200 && count <= h.audio_max && samples);
        assert((uintptr_t)samples % 2 == 0 && ((const uint8_t *)samples - chunk) % 4 == 0);
        for (unsigned i = 0; i < count; ++i) assert(samples[i] == (int16_t)(k * 1000 + i));
    }
    /* A file cut short, a wrong magic and nonsense fields are all refused. */
    assert(!video_header_parse(file, size, size - 1, &h));
    assert(!video_header_parse(file, 63, size, &h));
    uint8_t bad[512];
    memcpy(bad, file, sizeof(bad)); bad[0] = 'X'; assert(!video_header_parse(bad, sizeof(bad), size, &h));
    memcpy(bad, file, sizeof(bad)); bad[6] = 3; assert(!video_header_parse(bad, sizeof(bad), size, &h));
    memcpy(bad, file, sizeof(bad)); bad[10] = 7; bad[11] = 0; assert(!video_header_parse(bad, sizeof(bad), size, &h));
    memcpy(bad, file, sizeof(bad)); bad[10] = 99; assert(!video_header_parse(bad, sizeof(bad), size, &h)); /* odd */
    memcpy(bad, file, sizeof(bad)); bad[8] = 100; assert(!video_header_parse(bad, sizeof(bad), size, &h));
    memcpy(bad, file, sizeof(bad)); bad[12] = 31; assert(!video_header_parse(bad, sizeof(bad), size, &h)); /* 31 fps */
    memcpy(bad, file, sizeof(bad)); bad[16] = 0; bad[17] = 0; assert(!video_header_parse(bad, sizeof(bad), size, &h));
    memcpy(bad, file, sizeof(bad)); bad[27] = 0x40; assert(!video_header_parse(bad, sizeof(bad), size, &h)); /* huge chunk */
    if (audio) {
        memcpy(bad, file, sizeof(bad)); bad[30] = 4; bad[31] = 0; assert(!video_header_parse(bad, sizeof(bad), size, &h));
        memcpy(bad, file, sizeof(bad)); bad[20] = 0x44; assert(!video_header_parse(bad, sizeof(bad), size, &h)); /* rate */
    }
    /* The reader never trusts the sample count inside a chunk. */
    assert(video_header_parse(file, size, size, &h));
    if (audio) {
        uint8_t *chunk = file + video_chunk_offset(&h, 0);
        chunk[0] = 0xff; chunk[1] = 0xff;
        unsigned count; (void)video_chunk_audio(&h, chunk, &count); assert(count == h.audio_max);
    }
    free(file);
}

static void dither_tests(void) {
    /* The same 4x4 pattern the game view uses, for rows placed anywhere. */
    uint8_t image[200 * 180 / 4], old[5000], mine[5000], previous[sizeof(image)];
    unsigned seed = 12345;
    for (unsigned i = 0; i < sizeof(image); ++i) { seed = seed * 1103515245u + 12345u; image[i] = (uint8_t)(seed >> 16); }
    memset(old, 0, sizeof(old)); memset(mine, 0, sizeof(mine));
    game_view_reset();
    unsigned expected = game_view_convert_fast(image, old);
    assert(expected == 180);
    assert(video_dither_rows(image, 180, 10, mine, NULL) == 180);
    assert(!memcmp(old, mine, sizeof(old)));
    /* Row accounting against a previous copy. */
    assert(video_dither_rows(image, 180, 10, mine, previous) == 180);
    assert(video_dither_rows(image, 180, 10, mine, previous) == 0);
    image[50 * 7 + 3] ^= 0x55; image[50 * 9] ^= 1;
    assert(video_dither_rows(image, 180, 10, mine, previous) == 2);
    /* Pure shades are pure: white has no black dots, black is solid. */
    uint8_t shade[200 * 8 / 4]; memset(shade, 0x00, sizeof(shade));
    video_dither_rows(shade, 8, 0, mine, NULL);
    for (unsigned i = 0; i < 8 * 25; ++i) assert(mine[i] == 0xff);
    memset(shade, 0xff, sizeof(shade));
    video_dither_rows(shade, 8, 0, mine, NULL);
    for (unsigned i = 0; i < 8 * 25; ++i) assert(mine[i] == 0x00);
    /* 1-bit rows copy straight in and count only what changed. */
    uint8_t rows[25 * 20], prior[sizeof(rows)], panel[5000];
    memset(panel, 0, sizeof(panel));
    for (unsigned i = 0; i < sizeof(rows); ++i) rows[i] = (uint8_t)(i * 13);
    assert(video_copy_rows(rows, 20, 90, panel, prior) == 20);
    assert(!memcmp(panel + 90 * 25, rows, sizeof(rows)));
    assert(panel[89 * 25] == 0 && panel[110 * 25] == 0);
    assert(video_copy_rows(rows, 20, 90, panel, prior) == 0);
    rows[25 * 5 + 2] ^= 1;
    assert(video_copy_rows(rows, 20, 90, panel, prior) == 1);
    char text[16];
    video_format_time(text, sizeof(text), 75); assert(!strcmp(text, "01:15"));
    video_format_time(text, sizeof(text), 3725); assert(!strcmp(text, "1:02:05"));
    video_format_time(text, 4, 75); assert(!strcmp(text, "01:"));
}

int main(int argc, char **argv) {
    assert(argc == 5);
    file_tests(argv[1], 2, 112, true);
    file_tests(argv[2], 1, 200, false);
    file_tests(argv[3], 2, 180, true);
    dither_tests();
    return 0;
}
'''


def make(path, bits, height, audio):
    """Seven frames whose bytes name their index, with a counting 'audio' ramp."""
    w = vc.Writer(str(path), bits, height, 25, audio, 'test clip')
    for k in range(7):
        frame = bytearray(w.frame_bytes)
        frame[0] = k
        for i in range(1, 16):
            frame[i] = (i * 7 + k) & 255
        count = w.samples_for(k)
        samples = struct.pack(f'<{count}h', *[(k * 1000 + i) for i in range(count)]) if audio else b''
        w.add(bytes(frame), samples)
    w.close()


with tempfile.TemporaryDirectory(prefix='ibv-') as tmp:
    a, b, c = (Path(tmp) / n for n in ('a.ibv', 'b.ibv', 'c.ibv'))
    make(a, 2, 112, True)
    make(b, 1, 200, False)
    make(c, 2, 180, True)
    run(CODE, modules=['video_format.c', 'game_view.c'], scenarios=[[str(a), str(b), str(c), 'x']])
print('PASS: converter output parses in the firmware reader, bad headers refused, dither matches the game view')
