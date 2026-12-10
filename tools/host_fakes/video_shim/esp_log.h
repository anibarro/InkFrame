#pragma once
#include <stdio.h>
extern int video_shim_log;
#define ESP_LOGE(tag, ...) do { if (video_shim_log) { printf("E %s: ", tag); printf(__VA_ARGS__); printf("\n"); } } while (0)
#define ESP_LOGW(tag, ...) ESP_LOGE(tag, __VA_ARGS__)
#define ESP_LOGI(tag, ...) do { if (video_shim_log > 1) { printf("I %s: ", tag); printf(__VA_ARGS__); printf("\n"); } } while (0)
