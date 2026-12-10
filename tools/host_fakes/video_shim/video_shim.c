/* Host stand-ins for everything video_player.c touches outside itself: threads for tasks, a scripted
 * input queue, and a display that records what it was asked to show. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "board.h"
#include "fast_display.h"
#include "game_audio.h"
#include "input.h"
#include "screen.h"
#include "settings.h"
#include "storage.h"
#include "ssd1681_fast.h"
#include "ui.h"
#include "shim_state.h"

int video_shim_log;
shim_t shim = {.mode = DISPLAY_GRAYSCALE};

int64_t esp_timer_get_time(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

struct host_task { TaskFunction_t function; void *argument; };
static void *thread_main(void *p)
{
    struct host_task t = *(struct host_task *)p;
    free(p);
    t.function(t.argument);
    return NULL;
}
BaseType_t xTaskCreate(TaskFunction_t function, const char *name, uint32_t stack, void *argument,
                       UBaseType_t priority, TaskHandle_t *handle)
{
    (void)name; (void)stack; (void)priority; (void)handle;
    struct host_task *t = malloc(sizeof(*t));
    t->function = function; t->argument = argument;
    pthread_t id;
    if (pthread_create(&id, NULL, thread_main, t)) return 0;
    pthread_detach(id);
    return pdPASS;
}
void vTaskDelete(TaskHandle_t task) { (void)task; pthread_exit(NULL); }
void vTaskDelay(TickType_t ticks) { usleep(ticks ? ticks * 1000u : 100); }
UBaseType_t uxTaskPriorityGet(TaskHandle_t task) { (void)task; return 1; }
void vTaskPrioritySet(TaskHandle_t task, UBaseType_t priority) { (void)task; (void)priority; }

struct host_sem { pthread_mutex_t lock; pthread_cond_t cond; unsigned count, max; bool mutex; };
SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    struct host_sem *s = calloc(1, sizeof(*s));
    pthread_mutex_init(&s->lock, NULL); pthread_cond_init(&s->cond, NULL);
    s->count = 1; s->max = 1; s->mutex = true;
    return s;
}
SemaphoreHandle_t xSemaphoreCreateCounting(UBaseType_t max, UBaseType_t initial)
{
    struct host_sem *s = xSemaphoreCreateMutex();
    s->count = initial; s->max = max; s->mutex = false;
    return s;
}
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t wait)
{
    (void)wait;
    pthread_mutex_lock(&s->lock);
    while (!s->count) pthread_cond_wait(&s->cond, &s->lock);
    --s->count;
    pthread_mutex_unlock(&s->lock);
    return pdTRUE;
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t s)
{
    pthread_mutex_lock(&s->lock);
    BaseType_t ok = s->count < s->max;
    if (ok) ++s->count;
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->lock);
    return ok ? pdTRUE : pdFALSE;
}

void *heap_caps_malloc(size_t size, unsigned caps) { (void)caps; return malloc(size); }
void *heap_caps_calloc(size_t count, size_t size, unsigned caps) { (void)caps; return calloc(count, size); }
void *heap_caps_aligned_alloc(size_t alignment, size_t size, unsigned caps)
{
    (void)caps;
    return aligned_alloc(alignment, (size + alignment - 1) / alignment * alignment);
}
void heap_caps_free(void *pointer) { free(pointer); }

/* Audio: remember every sample in order, the way the codec queue would receive them. */
void game_audio_submit(const int16_t *mono, size_t count)
{
    pthread_mutex_lock(&shim.lock);
    if (shim.playing && shim.audio_count + count <= SHIM_AUDIO_MAX) {
        memcpy(shim.audio + shim.audio_count, mono, count * sizeof(*mono));
        shim.audio_count += count;
    } else ++shim.audio_dropped;
    ++shim.audio_blocks;
    pthread_mutex_unlock(&shim.lock);
}
void game_audio_set_playing(bool playing)
{
    pthread_mutex_lock(&shim.lock);
    shim.playing = playing;
    if (playing) ++shim.playing_on; else ++shim.playing_off;
    pthread_mutex_unlock(&shim.lock);
}
esp_err_t board_audio_start(void) { return ESP_OK; }
void game_audio_set_volume(float db) { (void)db; }
void game_audio_set_enabled(bool enabled) { (void)enabled; }
float settings_sound_db(uint8_t sound) { return -6.0f * (float)(SETTINGS_SOUND_MAX - sound); }

static settings_t settings = {.awake_seconds = 20, .sound = 3};
const settings_t *settings_get(void) { return &settings; }
esp_err_t storage_mount(void) { return ESP_OK; }
bool storage_list(const char *dir, const char *const *exts, size_t ext_count, file_list_t *out)
{ (void)dir; (void)exts; (void)ext_count; *out = (file_list_t){0}; return false; }
void storage_free(file_list_t *list) { *list = (file_list_t){0}; }
bool storage_path(char *out, size_t size, const char *dir, const char *name)
{
    const int n = snprintf(out, size, "%s/%s", dir, name);
    return n > 0 && (size_t)n < size;
}

/* Input is whatever the test script posted. */
void shim_post(input_type_t type, int x)
{
    pthread_mutex_lock(&shim.lock);
    if (shim.event_write - shim.event_read < SHIM_EVENTS)
        shim.events[shim.event_write++ % SHIM_EVENTS] = (input_event_t){.type = type, .x = (int16_t)x, .y = 100};
    pthread_mutex_unlock(&shim.lock);
}
bool input_wait(input_event_t *event, int32_t timeout_ms)
{
    (void)timeout_ms;
    pthread_mutex_lock(&shim.lock);
    const bool got = shim.event_read != shim.event_write;
    if (got) *event = shim.events[shim.event_read++ % SHIM_EVENTS];
    pthread_mutex_unlock(&shim.lock);
    return got;
}
void input_flush(void)
{
    pthread_mutex_lock(&shim.lock);
    shim.event_read = shim.event_write;
    pthread_mutex_unlock(&shim.lock);
}
void input_wait_release(void) {}
int ui_menu(const char *title, const char *const *items, unsigned count, unsigned *selected, bool small, int32_t idle_ms)
{ (void)title; (void)items; (void)count; (void)selected; (void)small; (void)idle_ms; return UI_BACK; }
bool ui_notice(const char *title, const char *line1, const char *line2, int32_t timeout_ms)
{
    (void)title; (void)line1; (void)line2; (void)timeout_ms;
    ++shim.notices;
    return true;
}

static uint8_t panel[SSD1681_FRAME_BYTES];
uint8_t *screen_frame(void) { return panel; }
void screen_set_mode(display_mode_t mode) { shim.mode = mode; }
bool screen_failed(void) { return shim.screen_failed; }
void screen_fail(void) { shim.screen_failed = true; }
bool screen_close(void) { return true; }
esp_err_t screen_full_refresh(ssd1681_handle_t d) { (void)d; ++shim.full_refreshes; shim.record(); return ESP_OK; }
unsigned screen_partial_activations(void) { return 1; }
bool screen_take_display(ssd1681_handle_t d, unsigned updates, bool analog)
{ (void)d; (void)updates; (void)analog; ++shim.handovers; return true; }

esp_err_t ssd1681_create(const ssd1681_config_t *c, ssd1681_handle_t *out) { (void)c; *out = (ssd1681_handle_t)&shim; return ESP_OK; }
esp_err_t ssd1681_enable_continuous_play(ssd1681_handle_t d) { (void)d; return ESP_OK; }
esp_err_t ssd1681_power_on(ssd1681_handle_t d) { (void)d; return ESP_OK; }
esp_err_t ssd1681_analog_power(ssd1681_handle_t d, bool on, ssd1681_timing_t *t) { (void)d; (void)on; (void)t; ++shim.analog_off; return ESP_OK; }
esp_err_t ssd1681_destroy(ssd1681_handle_t d) { (void)d; return ESP_OK; }

static const uint8_t *gray_image;
static game_view_t gray_view;
void fast_display_set_gray_game(const uint8_t *packed) { gray_image = packed; gray_view = (game_view_t){20, 28, 160, 144}; }
void fast_display_set_gray_game_view(const uint8_t *packed, game_view_t view) { gray_image = packed; gray_view = view; }
void fast_display_wait_slot(ssd1681_handle_t d, int64_t deadline)
{
    (void)d;
    int64_t wait = deadline - esp_timer_get_time();
    usleep(wait > 20000 ? 20000 : wait > 500 ? (useconds_t)wait : 500);
}
unsigned fast_display_pending(ssd1681_handle_t d) { (void)d; return shim.pending; }
esp_err_t fast_display_update(ssd1681_handle_t d, const uint8_t *frame)
{
    (void)d; (void)frame;
    ++shim.updates;
    shim.record();
    return ESP_OK;
}
esp_err_t fast_display_finish(ssd1681_handle_t d, const uint8_t *frame) { (void)d; (void)frame; return ESP_OK; }

/* What the panel would be told to show: the gray image's first byte, or a 1-bit frame's. */
int shim_shown_first_byte(void) { return gray_image ? gray_image[0] : panel[shim.panel_row * 25]; }
unsigned shim_gray_view_top(void) { return gray_view.y; }
unsigned shim_panel_byte(unsigned i) { return panel[i]; }

/* The OSD: remember the text instead of drawing glyphs. */
#include "draw.h"
void draw_text_centered(uint8_t *frame, int y, const char *text, unsigned scale, bool black)
{
    (void)frame; (void)y; (void)scale; (void)black;
    pthread_mutex_lock(&shim.lock);
    snprintf(shim.osd, sizeof(shim.osd), "%s", text);
    pthread_mutex_unlock(&shim.lock);
}
