#pragma once
#include <stdbool.h>
#include <stdint.h>

#define UI_BACK (-1)
#define UI_TIMEOUT (-2)
#define UI_FAILED (-3)

/* A list the buttons and touch both drive. BOOT moves down (hold: up), PWR picks, both buttons or a
 * long touch go back; tap an item to pick it, swipe up or down for the next or previous page.
 * small: 10 rows of small text instead of 7 large ones. Returns the item, UI_BACK, UI_TIMEOUT after
 * idle_ms without input (negative: never), or UI_FAILED if the panel failed. */
int ui_menu(const char *title, const char *const *items, unsigned count, unsigned *selected, bool small, int32_t idle_ms);

/* A message until any input or timeout_ms. False if the panel failed. */
bool ui_notice(const char *title, const char *line1, const char *line2, int32_t timeout_ms);

/* Waits for input while keeping the panel serviced. False on timeout. */
#include "input.h"
bool ui_wait(input_event_t *event, int64_t until);
