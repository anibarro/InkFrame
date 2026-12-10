#pragma once
/* Threads stand in for tasks so the real video_player.c runs unchanged on the host. */
#include <stdint.h>
typedef unsigned UBaseType_t;
typedef int BaseType_t;
typedef uint32_t TickType_t;
#define pdPASS 1
#define pdTRUE 1
#define pdFALSE 0
#define pdMS_TO_TICKS(ms) (ms)
#define portMAX_DELAY 0xffffffffu
