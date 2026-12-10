#!/usr/bin/env python3
"""Runs the real video_player.c on the host, threads standing in for tasks: streaming from a file,
frame pacing, sound order, pause, seeking, end of file and a failing card."""
import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

try:
    import numpy  # noqa: F401  (tools/video_convert.py needs it to write the test files)
except ImportError:
    print('SKIP: numpy is not installed (needed by tools/video_convert.py)')
    sys.exit(0)
sys.path.insert(0, str(Path(__file__).resolve().parent))
import host_build as hb
import video_convert as vc

ROOT = hb.ROOT
SHIM = ROOT / 'tools/host_fakes/video_shim'

CODE = r'''
#include <assert.h>
#include <stdlib.h>
#include "shim_state.h"
#include <string.h>
#include <unistd.h>
#include "video_player.c"

#define ASSERT(c, ...) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); exit(1); } } while (0)

static void record(void)
{
    pthread_mutex_lock(&shim.lock);
    if (shim.shown_count < SHIM_SHOWN_MAX) shim.shown[shim.shown_count++] = shim_shown_first_byte();
    pthread_mutex_unlock(&shim.lock);
}
static void ms(unsigned n) { usleep(n * 1000u); }
static void press(input_type_t type) { shim_post(type, 0); ms(150); }
static void tap(int x) { shim_post(IN_TAP, x); ms(150); }
static uint32_t position(void) { return atomic_load(&P.position); }

/* Every chunk's sound must arrive whole and in order within a run; a seek may jump to any chunk. */
static unsigned verify_audio(const char *path, unsigned expect_jumps, bool allow_partial_last)
{
    size_t size; FILE *f = fopen(path, "rb"); ASSERT(f, "open");
    fseek(f, 0, SEEK_END); size = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *file = malloc(size); ASSERT(fread(file, 1, size, f) == size, "read"); fclose(f);
    video_header_t h; ASSERT(video_header_parse(file, size, size, &h), "header");
    size_t at = 0; int previous = -2; unsigned jumps = 0, chunks = 0;
    while (at < shim.audio_count) {
        const unsigned k = (unsigned)((uint16_t)shim.audio[at] / 61);
        ASSERT(k < h.frames, "chunk %u at %zu", k, at);
        unsigned count; const int16_t *s = video_chunk_audio(&h, file + video_chunk_offset(&h, k), &count);
        size_t n = count;
        if (shim.audio_count - at < n) { ASSERT(allow_partial_last, "short tail"); n = shim.audio_count - at; }
        ASSERT(!memcmp(shim.audio + at, s, n * sizeof(*s)), "chunk %u differs at %zu", k, at);
        if ((int)k != previous + 1) ++jumps;
        previous = (int)k; at += n; ++chunks;
    }
    free(file);
    ASSERT(jumps == expect_jumps, "jumps %u expected %u (chunks %u)", jumps, expect_jumps, chunks);
    return chunks;
}

static bool increasing(void)
{
    for (unsigned i = 1; i < shim.shown_count; ++i) if (shim.shown[i] < shim.shown[i - 1]) return false;
    return true;
}
static unsigned decreases(void)
{
    unsigned n = 0;
    for (unsigned i = 1; i < shim.shown_count; ++i) if (shim.shown[i] < shim.shown[i - 1]) ++n;
    return n;
}

static void *script_pause(void *unused)
{
    (void)unused;
    ms(900); press(IN_BOOT);               /* pause */
    ms(500); uint32_t p1 = position();
    pthread_mutex_lock(&shim.lock); bool playing = shim.playing; char osd[48]; strcpy(osd, shim.osd); pthread_mutex_unlock(&shim.lock);
    ASSERT(!playing, "sound off while paused");
    ASSERT(!strncmp(osd, "PAUSED", 6), "osd '%s'", osd);
    ms(600); ASSERT(position() == p1, "moved while paused: %u -> %u", p1, position());
    unsigned updates = shim.updates; ms(300); ASSERT(shim.updates - updates <= 1, "display idles while paused");
    tap(100);                              /* tapping the middle resumes */
    ms(700); ASSERT(position() > p1 + 8, "no progress after resume: %u", position());
    pthread_mutex_lock(&shim.lock); ASSERT(shim.playing, "sound back"); strcpy(osd, shim.osd); pthread_mutex_unlock(&shim.lock);
    ASSERT(!strncmp(osd, "PLAY", 4), "osd '%s'", osd);
    press(IN_BOTH);
    return NULL;
}

static void *script_seek(void *unused)
{
    (void)unused;
    ms(900); press(IN_PWR);                /* +10 s */
    ms(500); ASSERT(position() >= 300, "seek forward: %u", position());
    pthread_mutex_lock(&shim.lock); char osd[48]; strcpy(osd, shim.osd); pthread_mutex_unlock(&shim.lock);
    ASSERT(!strncmp(osd, "SEEK", 4), "osd '%s'", osd);
    press(IN_BOOT_HOLD);                   /* -10 s */
    ms(400); ASSERT(position() < 140, "seek back: %u", position());
    tap(180);                              /* right third: +10 s */
    ms(400); ASSERT(position() >= 300, "next: %u", position());
    press(IN_TOUCH_HOLD);
    return NULL;
}

static void *script_still(void *unused)
{
    (void)unused;
    ms(900); press(IN_BOOT);
    ms(400);
    pthread_mutex_lock(&shim.lock); size_t audio = shim.audio_count; pthread_mutex_unlock(&shim.lock);
    press(IN_SWIPE_RIGHT);                 /* -60 s, clamps to the start */
    ms(500); ASSERT(position() == 0, "still seek to start: %u", position());
    pthread_mutex_lock(&shim.lock); ASSERT(shim.audio_count == audio, "no sound while seeking paused"); ASSERT(!shim.playing, "still silent"); pthread_mutex_unlock(&shim.lock);
    pthread_mutex_lock(&shim.lock); int last_shown = shim.shown[shim.shown_count - 1]; pthread_mutex_unlock(&shim.lock);
    ASSERT(last_shown == 0, "shows the first frame again (%d)", last_shown);
    unsigned before = position(); ms(500); ASSERT(position() == before, "still paused");
    press(IN_BOOT);                        /* resume from the start */
    ms(600); ASSERT(position() > 5, "playing again: %u", position());
    press(IN_BOTH);                        /* both board buttons */
    return NULL;
}

int main(int argc, char **argv)
{
    ASSERT(argc == 3, "usage");
    const char *scenario = argv[1], *path = argv[2];
    pthread_mutex_init(&shim.lock, NULL);
    shim.record = record;
    if (!strcmp(scenario, "badopen")) {
        ASSERT(!open_path(path, "bad"), "garbage opens");
        ASSERT(!P.ring && !P.file, "nothing left allocated");
        return 0;
    }
    shim.mode = !strcmp(scenario, "dither1") ? DISPLAY_DITHERED : DISPLAY_GRAYSCALE;
    ASSERT(open_path(path, "clip"), "open");
    shim.panel_row = video_top(&P.h);
    pthread_t script; bool scripted = true;
    void *(*fn)(void *) = !strcmp(scenario, "pause") ? script_pause : !strcmp(scenario, "seek") ? script_seek :
                          !strcmp(scenario, "still") ? script_still : NULL;
    if (fn) pthread_create(&script, NULL, fn, NULL); else scripted = false;
    int64_t t0 = esp_timer_get_time();
    if (!strcmp(scenario, "fail")) {
        /* The card goes bad after the header: the chunks beyond this point read short. */
        FILE *f = fopen(path, "r+b"); ASSERT(f && !ftruncate(fileno(f), (off_t)video_chunk_offset(&P.h, 12) + 100), "truncate"); fclose(f);
    }
    P.audio_ok = true;
    end_t end = play("test", shim.mode == DISPLAY_GRAYSCALE);
    double seconds = (esp_timer_get_time() - t0) / 1e6;
    if (scripted) pthread_join(script, NULL);
    ASSERT(shim.handovers == 1 && shim.full_refreshes == 1, "one display session");
    ASSERT(!P.running, "pipeline stopped");
    pipeline_stop(); pipeline_stop();   /* harmless when already stopped */
    if (!strcmp(scenario, "full") || !strcmp(scenario, "dither1")) {
        const unsigned frames = P.h.frames;
        ASSERT(end == END_FINISHED, "end %d", end);
        ASSERT(increasing() && shim.shown_count >= frames / 3, "shown %u", shim.shown_count);
        ASSERT(shim.shown[shim.shown_count - 1] >= (int)frames - 3, "last shown %d", shim.shown[shim.shown_count - 1]);
        const double expected = frames / (double)P.h.fps;
        ASSERT(seconds > expected && seconds < expected + 1.6, "took %.2f s for %.2f s of video", seconds, expected);
        if (P.h.audio_rate) {
            ASSERT(shim.audio_dropped == 0, "dropped %u", shim.audio_dropped);
            ASSERT(verify_audio(path, 1, false) == frames, "all chunks");
            ASSERT(shim.playing_on == 1 && !shim.playing, "sound on once, off at the end");
        } else ASSERT(shim.audio_count == 0 && shim.playing_on == 0, "silent file stays silent");
    } else if (!strcmp(scenario, "pause")) {
        ASSERT(end == END_BACK, "end %d", end);
        ASSERT(increasing(), "frames never go back");
        verify_audio(path, 2, true);     /* the run before the pause and the run after it */
        ASSERT(shim.playing_on == 2, "sound restarted once");
    } else if (!strcmp(scenario, "seek")) {
        ASSERT(end == END_BACK, "end %d", end);
        ASSERT(decreases() == 1, "decreases %u", decreases());
        verify_audio(path, 4, true);
    } else if (!strcmp(scenario, "still")) {
        ASSERT(end == END_BACK, "end %d", end);
        verify_audio(path, 2, true);
    } else if (!strcmp(scenario, "fail")) {
        ASSERT(end == END_ERROR, "end %d", end);
        ASSERT(seconds < 4.0, "gave up after %.1f s", seconds);
    }
    close_video();
    return 0;
}
'''


def make(path, frames, bits=2, height=112, audio=True, fps=30):
    w = vc.Writer(str(path), bits, height, fps, audio, 'clip')
    top_row = 25 if bits == 1 else 50
    for k in range(frames):
        frame = bytearray(w.frame_bytes)
        frame[:top_row] = bytes([k & 255]) * top_row   # the first row names its frame
        count = w.samples_for(k)
        samples = struct.pack(f'<{count}h', *[(k * 61 + i * 3) & 0x7fff for i in range(count)]) if audio else b''
        w.add(bytes(frame), samples)
    w.close()


def build(workdir, sanitizer):
    source = workdir / 'test.c'
    source.write_text(CODE)
    includes = [SHIM, *hb.INCLUDES]
    cmd = ['cc', '-std=c11', '-D_GNU_SOURCE', '-Wall', '-Wextra', '-Werror', '-O1', '-g', '-pthread',
           f'-fsanitize={sanitizer}', *[f'-I{p}' for p in includes], str(source),
           str(ROOT / 'main/video_format.c'), str(SHIM / 'video_shim.c'), '-o', str(workdir / f'test-{sanitizer.split(",")[0]}'), '-lm']
    if subprocess.run(cmd).returncode:
        sys.exit('host test failed to compile')
    return workdir / f'test-{sanitizer.split(",")[0]}'


with tempfile.TemporaryDirectory(prefix='video-pipe-') as tmp:
    tmp = Path(tmp)
    for sanitizer in ('address,undefined', 'thread'):
        binary = build(tmp, sanitizer)
        clips = {}
        for name, frames, kw in (('full', 45, {}), ('dither1', 45, {'bits': 1}), ('silent', 30, {'audio': False}),
                                 ('pause', 300, {}), ('seek', 450, {}), ('still', 300, {}), ('fail', 90, {})):
            clips[name] = tmp / f'{name}.ibv'
            make(clips[name], frames, **kw)
        junk = tmp / 'junk.ibv'
        junk.write_bytes(b'IBV1' + b'\0' * 600)
        env = {**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0', 'TSAN_OPTIONS': 'halt_on_error=1 report_signal_unsafe=0'}
        for scenario, clip in (('badopen', junk), ('full', clips['full']), ('dither1', clips['dither1']),
                               ('full', clips['silent']), ('pause', clips['pause']), ('seek', clips['seek']),
                               ('still', clips['still']), ('fail', clips['fail'])):
            result = subprocess.run([str(binary), scenario, str(clip)], env=env, timeout=60)
            if result.returncode:
                sys.exit(f'{scenario} ({sanitizer}) failed with {result.returncode}')
print('PASS: real player code streams, paces, pauses, seeks and survives a failing card (address+thread sanitizers)')
