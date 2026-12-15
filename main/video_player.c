#include "video_player.h"
#include "board.h"
#include "draw.h"
#include "fast_display.h"
#include "game_audio.h"
#include "game_view.h"
#include "input.h"
#include "screen.h"
#include "settings.h"
#include "storage.h"
#include "ui.h"
#include "video_format.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <dirent.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

static const char *TAG = "video";

#define VIDEO_DIR STORAGE_VIDEOS
#define RING_SLOTS 20
/* Codec power-up swallows blocks queued before it is ready; wait for it before the first one. */
#define AUDIO_START_MS 250
/* The picture leads its sound by about this much: the panel needs a scan to show a frame and the
 * audio path buffers about 50 ms. Tune here if lips and sound drift apart on the board. */
#define PICTURE_DELAY_US 30000
#define SEEK_SMALL_S 10
#define SEEK_LARGE_S 60
#define OSD_US 1500000

/* ---- Streaming: a reader task fills a ring from the card, a clock task paces everything. ---- */

typedef struct {
    video_header_t h;
    FILE *file;
    uint8_t *ring;
    unsigned slots;
    _Atomic int32_t slot_index[RING_SLOTS];
    _Atomic uint32_t consumed, position, frame_seq;
    _Atomic bool stop, read_failed, ended;
    SemaphoreHandle_t done, frame_lock;
    uint8_t *published;
    uint32_t start;
    bool sound, still, running, audio_ok;
} pipe_t;

static pipe_t P;

static void fail_read(void)
{
    if (!atomic_load(&P.stop)) atomic_store(&P.read_failed, true);
}

static const uint8_t *chunk(uint32_t k) { return P.ring + (size_t)(k % P.slots) * P.h.chunk_bytes; }

static void reader_task(void *unused)
{
    (void)unused;
    uint32_t r = P.start;
    if (fseek(P.file, (long)video_chunk_offset(&P.h, r), SEEK_SET)) atomic_store(&P.read_failed, true);
    while (!atomic_load(&P.stop) && !atomic_load(&P.read_failed) && r < P.h.frames) {
        if (r >= atomic_load(&P.consumed) + P.slots) { vTaskDelay(pdMS_TO_TICKS(5)); continue; }
        const unsigned slot = r % P.slots;
        atomic_store(&P.slot_index[slot], -1);
        if (fread(P.ring + (size_t)slot * P.h.chunk_bytes, 1, P.h.chunk_bytes, P.file) != P.h.chunk_bytes) {
            ESP_LOGE(TAG, "VIDEO_READ_FAILED,chunk,%" PRIu32, r);
            atomic_store(&P.read_failed, true);
            break;
        }
        atomic_store(&P.slot_index[slot], (int32_t)r);
        ++r;
    }
    xSemaphoreGive(P.done);
    vTaskDelete(NULL);
}

static bool wait_ready(uint32_t k, int64_t timeout_us)
{
    const int64_t until = esp_timer_get_time() + timeout_us;
    while (atomic_load(&P.slot_index[k % P.slots]) != (int32_t)k) {
        if (atomic_load(&P.stop) || atomic_load(&P.read_failed) || esp_timer_get_time() > until) return false;
        vTaskDelay(1);
    }
    return true;
}

static bool sleep_until(int64_t us)
{
    for (;;) {
        if (atomic_load(&P.stop)) return false;
        const int64_t wait = us - esp_timer_get_time();
        if (wait < 1000) return true;
        /* Short slices: stop is a flag, not a notification, so a finished task is never signalled. */
        vTaskDelay((TickType_t)(wait / 1000 > 10 ? 10 : wait / 1000));
    }
}

static void publish(uint32_t k)
{
    xSemaphoreTake(P.frame_lock, portMAX_DELAY);
    memcpy(P.published, video_chunk_frame(chunk(k)), P.h.frame_bytes);
    atomic_store(&P.position, k);
    atomic_fetch_add(&P.frame_seq, 1);
    xSemaphoreGive(P.frame_lock);
}

static void submit_audio(uint32_t k)
{
    unsigned count;
    const int16_t *samples = video_chunk_audio(&P.h, chunk(k), &count);
    while (P.sound && count) {
        const unsigned n = count > GAME_AUDIO_BLOCK_SAMPLES ? GAME_AUDIO_BLOCK_SAMPLES : count;
        game_audio_submit(samples, n);
        samples += n; count -= n;
    }
}

/* One tick per video frame: show frame k, then, half a frame later, queue the sound of frame k+1,
 * so the audio queue never holds more than about a frame and a half. */
static void clock_task(void *unused)
{
    (void)unused;
    const unsigned fps = P.h.fps;
    uint32_t k = P.start;
    if (!wait_ready(k, 3000000)) { fail_read(); goto done; }
    publish(k);
    if (P.still) goto done; /* One picture, no sound and no clock: a first frame or a paused seek. */
    if (P.sound) {
        game_audio_set_playing(true);
        if (!sleep_until(esp_timer_get_time() + AUDIO_START_MS * 1000)) goto done;
        submit_audio(k);
    }
    int64_t t0 = esp_timer_get_time() + PICTURE_DELAY_US;
    for (; k < P.h.frames; ++k) {
        const int64_t due = t0 + (int64_t)(k - P.start) * 1000000 / fps, half = 500000 / fps;
        if (!sleep_until(due)) goto done;
        atomic_store(&P.consumed, k);
        if (!wait_ready(k, 3000000)) { fail_read(); goto done; }
        /* A stall (slow card, long scan) restarts the schedule instead of racing to catch up. */
        const int64_t late = esp_timer_get_time() - due;
        if (late > 5000000 / (int64_t)fps) t0 += late;
        if (k != P.start) publish(k);
        if (!sleep_until(due + late + half)) goto done;
        if (k + 1 < P.h.frames && wait_ready(k + 1, 1000000 / fps)) submit_audio(k + 1);
    }
    if (sleep_until(t0 + (int64_t)(P.h.frames - P.start) * 1000000 / fps)) atomic_store(&P.ended, true);
done:
    xSemaphoreGive(P.done);
    vTaskDelete(NULL);
}

typedef enum { RUN, RUN_MUTE, STILL } run_t;

static bool pipeline_start(uint32_t start, run_t mode)
{
    atomic_store(&P.stop, false); atomic_store(&P.read_failed, false); atomic_store(&P.ended, false);
    atomic_store(&P.consumed, start);
    for (unsigned i = 0; i < RING_SLOTS; ++i) atomic_store(&P.slot_index[i], -1);
    P.start = start;
    P.sound = mode == RUN && P.h.audio_rate != 0 && P.audio_ok;
    P.still = mode == STILL;
    if (xTaskCreate(reader_task, "vid_read", 6144, NULL, 5, NULL) != pdPASS) return false;
    if (xTaskCreate(clock_task, "vid_clock", 4096, NULL, 18, NULL) != pdPASS) {
        atomic_store(&P.stop, true);
        xSemaphoreTake(P.done, portMAX_DELAY);
        return false;
    }
    P.running = true;
    return true;
}

static void pipeline_stop(void)
{
    if (!P.running) return;
    atomic_store(&P.stop, true);
    xSemaphoreTake(P.done, portMAX_DELAY);
    xSemaphoreTake(P.done, portMAX_DELAY);
    if (P.audio_ok) game_audio_set_playing(false);
    P.running = false;
}

/* ---- Playback screen. ---- */

static void osd_text(uint8_t *panel, const video_header_t *h, const char *label, uint32_t frame)
{
    char now[12], total[12], text[40];
    video_format_time(now, sizeof(now), frame / h->fps);
    video_format_time(total, sizeof(total), h->frames / h->fps);
    snprintf(text, sizeof(text), "%s %s / %s", label ? label : "", now, total);
    const unsigned top = video_top(h), bottom = top + h->height;
    /* Black text on a white strip in the bar below the picture; a picture with no bar gets none. */
    const unsigned height = 200 - bottom;
    if (height < 9) return;
    memset(panel + bottom * DRAW_ROW_BYTES, label ? 0xff : 0x00, height * DRAW_ROW_BYTES);
    if (label) draw_text_centered(panel, (int)(bottom + (height - 7) / 2), text, 1, true);
}

static unsigned convert(const video_header_t *h, uint8_t *panel, const uint8_t *snapshot,
                        uint8_t *previous, bool gray, bool first)
{
    const unsigned top = video_top(h);
    uint8_t *const prior = first ? NULL : previous;
    if (h->bits == 2 && gray) {
        fast_display_set_gray_game_view(snapshot, (game_view_t){0, (uint8_t)top, VIDEO_WIDTH, (uint8_t)h->height});
        return 1;
    }
    fast_display_set_gray_game(NULL);
    if (h->bits == 2) return video_dither_rows(snapshot, h->height, top, panel, prior);
    return video_copy_rows(snapshot, h->height, top, panel, prior);
}

typedef enum { END_BACK, END_FINISHED, END_ERROR, END_IDLE } end_t;

/* Starts a one-picture run at `start` and waits for it; the picture ends up in P.published. */
static bool still_frame(uint32_t start)
{
    const uint32_t before = atomic_load(&P.frame_seq);
    if (!pipeline_start(start, STILL)) return false;
    for (int i = 0; i < 300 && atomic_load(&P.frame_seq) == before && !atomic_load(&P.read_failed); ++i)
        vTaskDelay(pdMS_TO_TICKS(10));
    pipeline_stop();
    return atomic_load(&P.frame_seq) != before;
}

/* Touch zones across the screen: left third seeks back, middle pauses, right third seeks ahead. */
static int zone(int x) { return x < 67 ? -1 : x >= 133 ? 1 : 0; }

static end_t play(const char *title, bool gray)
{
    uint8_t *const panel = screen_frame();
    const video_header_t *const h = &P.h;
    uint8_t *snapshot = heap_caps_calloc(1, h->frame_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *previous = heap_caps_calloc(1, h->frame_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!snapshot || !previous || !still_frame(0)) {
        const bool memory = snapshot && previous;
        heap_caps_free(snapshot); heap_caps_free(previous);
        ui_notice("VIDEO ERROR", memory ? "CANNOT READ THE FILE" : "OUT OF MEMORY", title, 10000);
        return END_ERROR;
    }
    const UBaseType_t caller_priority = uxTaskPriorityGet(NULL);
    vTaskPrioritySet(NULL, 20);
    end_t result = END_BACK;
    uint32_t frame = 0, shown_seq;
    bool paused = false;
    screen_set_mode(gray ? DISPLAY_GRAYSCALE : DISPLAY_DITHERED);
    memset(panel, 0x00, SSD1681_FRAME_BYTES);
    memcpy(snapshot, P.published, h->frame_bytes);
    shown_seq = atomic_load(&P.frame_seq);
    (void)convert(h, panel, snapshot, previous, gray, true);
    ssd1681_handle_t d = NULL;
    esp_err_t error = ssd1681_create(NULL, &d);
    if (!error) error = ssd1681_enable_continuous_play(d);
    if (!error) error = ssd1681_power_on(d);
    unsigned activations = 0;
    if (!error) { error = screen_full_refresh(d); ++activations; }
    /* The opening picture is up: now start the clock and the sound. */
    if (!error && !pipeline_start(0, RUN)) result = END_ERROR;
    int64_t next_image = 0, last_change = esp_timer_get_time(), osd_until = 0, last_input = last_change;
    bool analog_on = false, osd_shown = false, dirty = false;
    input_flush();
    while (!error && !screen_failed() && result == END_BACK) {
        /* BOOT pauses (hold: seek back), PWR seeks ahead (hold: repeat), both buttons exit.
         * Touch: tap the left, middle or right third; swipe for a minute; long press exits. */
        const int64_t now0 = esp_timer_get_time();
        input_event_t e;
        int seek = 0;
        bool toggle = false, leave = false;
        while (input_wait(&e, 0)) {
            last_input = now0;
            switch (e.type) {
            case IN_BOTH: case IN_TOUCH_HOLD: leave = true; break;
            case IN_BOOT: toggle = true; break;
            case IN_PWR: case IN_PWR_HOLD: seek = SEEK_SMALL_S; break;
            case IN_BOOT_HOLD: seek = -SEEK_SMALL_S; break;
            case IN_SWIPE_LEFT: seek = SEEK_LARGE_S; break;
            case IN_SWIPE_RIGHT: seek = -SEEK_LARGE_S; break;
            case IN_TAP: if (zone(e.x)) seek = zone(e.x) * SEEK_SMALL_S; else toggle = true; break;
            default: break;
            }
        }
        if (leave) break;
        /* Paused for the SLEEP time without input: playback ends so the board can go to sleep. A playing
         * video never times out. */
        if (paused && now0 - last_input > (int64_t)settings_get()->awake_seconds * 1000000) { result = END_IDLE; break; }
        if (seek || toggle) {
            const uint32_t current = atomic_load(&P.position);
            int64_t target = current;
            if (seek) target += (int64_t)seek * h->fps;
            if (target < 0) target = 0;
            if (target >= (int64_t)h->frames) target = h->frames - 1;
            pipeline_stop();
            if (toggle && !seek) paused = !paused;
            if (paused) {
                /* Seeking while paused shows the new picture and stays paused. */
                if (seek && !still_frame((uint32_t)target)) { result = END_ERROR; break; }
            } else if (!pipeline_start((uint32_t)target, RUN)) { result = END_ERROR; break; }
            osd_text(panel, h, paused ? "PAUSED" : seek ? "SEEK" : "PLAY", (uint32_t)target);
            osd_shown = true; dirty = true; osd_until = paused ? 0 : now0 + OSD_US; next_image = 0;
        }
        if (atomic_load(&P.read_failed)) { result = END_ERROR; break; }
        if (atomic_load(&P.ended) && !paused) { result = END_FINISHED; break; }

        fast_display_wait_slot(d, next_image);
        const int64_t now = esp_timer_get_time();
        unsigned rows = 0;
        if (now >= next_image) {
            const uint32_t seq = atomic_load(&P.frame_seq);
            if (seq != shown_seq) {
                xSemaphoreTake(P.frame_lock, portMAX_DELAY);
                memcpy(snapshot, P.published, h->frame_bytes);
                shown_seq = atomic_load(&P.frame_seq); frame = atomic_load(&P.position);
                xSemaphoreGive(P.frame_lock);
                rows = convert(h, panel, snapshot, previous, gray, false);
            }
            if (osd_shown && !paused && osd_until && now >= osd_until) {
                osd_text(panel, h, NULL, 0); osd_shown = false; dirty = true;
            }
            if (dirty) { rows = rows ? rows : 1; dirty = false; }
            next_image = fast_display_next_image(next_image, now);
        }
        if (rows) last_change = now;
        const unsigned settling = fast_display_pending(d);
        if (rows || settling) {
            error = fast_display_update(d, panel);
            activations += screen_partial_activations();
            if (error) break;
            analog_on = true;
        } else if (analog_on && now - last_change >= 750000) {
            ssd1681_timing_t timing;
            error = ssd1681_analog_power(d, false, &timing);
            analog_on = false;
        }
        /* Paused with nothing left to draw: poll the controls without running the display loop. */
        if (paused && !rows && !settling) { vTaskDelay(pdMS_TO_TICKS(20)); next_image = 0; }
    }
    pipeline_stop();
    fast_display_set_gray_game(NULL);
    if (error == ESP_OK && !screen_failed()) {
        if (screen_take_display(d, activations, analog_on)) d = NULL;
        else error = fast_display_finish(d, panel);
    }
    esp_err_t off = ssd1681_destroy(d);
    if (error == ESP_OK) error = off;
    if (error != ESP_OK) { screen_fail(); result = END_ERROR; }
    ESP_LOGI(TAG, "VIDEO_END,frame,%" PRIu32 ",of,%" PRIu32 ",result,%d,error,%d", frame, h->frames, result, error);
    vTaskPrioritySet(NULL, caller_priority);
    heap_caps_free(snapshot); heap_caps_free(previous);
    return result;
}

/* Opens the file, checks it, and allocates the ring; false leaves nothing allocated. */
static bool open_path(const char *path, const char *name)
{
    struct stat info;
    if (stat(path, &info) || !S_ISREG(info.st_mode)) return false;
    P.file = fopen(path, "rb");
    if (!P.file) return false;
    setvbuf(P.file, NULL, _IONBF, 0);
    uint8_t header[VIDEO_HEADER_FIELDS];
    if (fread(header, 1, sizeof(header), P.file) != sizeof(header) ||
        !video_header_parse(header, sizeof(header), (uint64_t)info.st_size, &P.h)) {
        fclose(P.file); P.file = NULL;
        return false;
    }
    P.slots = RING_SLOTS;
    /* Aligned so the card can DMA straight into PSRAM instead of bouncing each sector. */
    P.ring = heap_caps_aligned_alloc(64, (size_t)P.slots * P.h.chunk_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    P.published = heap_caps_calloc(1, P.h.frame_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!P.done) P.done = xSemaphoreCreateCounting(2, 0);
    if (!P.frame_lock) P.frame_lock = xSemaphoreCreateMutex();
    atomic_store(&P.frame_seq, 0); atomic_store(&P.position, 0);
    P.running = false;
    if (!P.ring || !P.published || !P.done || !P.frame_lock) {
        heap_caps_free(P.ring); heap_caps_free(P.published);
        P.ring = P.published = NULL;
        fclose(P.file); P.file = NULL;
        return false;
    }
    ESP_LOGI(TAG, "VIDEO_OPEN,file,%s,bits,%u,height,%u,fps,%u,frames,%" PRIu32 ",audio,%" PRIu32 ",chunk,%" PRIu32,
             name, P.h.bits, P.h.height, P.h.fps, P.h.frames, P.h.audio_rate, P.h.chunk_bytes);
    return true;
}

static bool open_video(const char *name)
{
    char path[STORAGE_PATH_BYTES];
    if (!storage_path(path, sizeof(path), VIDEO_DIR, name)) return false;
    return open_path(path, name);
}

static void close_video(void)
{
    if (P.file) fclose(P.file);
    P.file = NULL;
    heap_caps_free(P.ring); heap_caps_free(P.published);
    P.ring = P.published = NULL;
}

bool video_player_select(bool *idle)
{
    *idle = false;
    if (storage_mount()) return ui_notice("CARD ERROR", "CANNOT READ SD CARD", "", 10000);
    static const char *const exts[] = {".ibv"};
    file_list_t videos;
    if (!storage_list(VIDEO_DIR, exts, 1, &videos) || !videos.count) {
        storage_free(&videos);
        return ui_notice("NO VIDEOS", "PUT IBV FILES IN /VIDEOS", "MAKE THEM WITH VIDEO_CONVERT.PY", 10000);
    }
    const char **items = heap_caps_calloc(videos.count, sizeof(*items), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!items) { storage_free(&videos); return ui_notice("VIDEO ERROR", "OUT OF MEMORY", "", 10000); }
    for (size_t i = 0; i < videos.count; ++i) items[i] = videos.names[i];
    unsigned selected = 0;
    bool ok = true;
    while (ok) {
        const int choice = ui_menu("VIDEOS", items, (unsigned)videos.count, &selected,
                                   settings_get()->awake_seconds * 1000);
        if (choice == UI_FAILED) { ok = false; break; }
        if (choice == UI_TIMEOUT) { *idle = true; break; }
        if (choice < 0) break;
        const char *name = videos.names[choice];
        if (!open_video(name)) {
            ok = ui_notice("VIDEO ERROR", "CANNOT OPEN OR NOT AN IBV FILE", name, 10000);
            continue;
        }
        /* The audio component starts with output disabled: enable it at the chosen level, or leave
         * the codec off when sound is off. */
        const uint8_t sound = settings_get()->sound;
        P.audio_ok = P.h.audio_rate && sound && board_audio_start() == ESP_OK;
        if (P.audio_ok) {
            game_audio_set_volume(settings_sound_db(sound));
            game_audio_set_enabled(true);
        }
        char title[sizeof(P.h.title)];
        memcpy(title, P.h.title, sizeof(title));
        if (!screen_close()) { close_video(); ok = false; break; }
        input_wait_release();
        const end_t end = play(title, P.h.bits == 2 && !settings_get()->video_dither);
        close_video();
        board_audio_stop(); /* the sound chip is only powered while a video plays */
        if (end == END_FINISHED && (unsigned)choice + 1 < videos.count) selected = (unsigned)choice + 1;
        if (screen_failed()) { ok = false; break; }
        if (end == END_IDLE) { *idle = true; break; }
        if (end == END_ERROR) ok = ui_notice("VIDEO ERROR", "PLAYBACK STOPPED", "CHECK CARD AND FILE", 10000);
    }
    board_audio_stop();
    heap_caps_free(items);
    storage_free(&videos);
    return ok && !screen_failed();
}
