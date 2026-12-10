#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "display_mode.h"
#include "game_view.h"
#include "ssd1681_fast.h"

/* One presenter owns the panel between videos: menus and black-and-white photos in the panel's stock
 * mode, four-gray photos in the driver's grayscale mode. */
uint8_t *screen_frame(void);
void screen_set_mode(display_mode_t mode);
display_mode_t screen_mode(void);
/* Packed 2-bit image (0 white .. 3 black) driven over `view` in grayscale mode; NULL for none. */
void screen_set_gray(const uint8_t *packed, game_view_t view);

/* Shows the frame: a partial update when the panel is already showing something in this mode. */
bool screen_show(void);
/* Shows the frame with a full refresh, then drives any grays until they are done. */
bool screen_show_clean(void);
/* Settling updates and analog power-down; call while idle. Returns the next time it has work. */
int64_t screen_service(void);
/* Powers the panel off; what it shows stays. */
bool screen_close(void);
bool screen_failed(void);
void screen_fail(void);

/* Text screen in the stock mode. */
bool screen_message(const char *title, const char *line1, const char *line2, const char *footer);

/* For the video player, which runs the panel itself and then hands it back. */
esp_err_t screen_full_refresh(ssd1681_handle_t d);
unsigned screen_partial_activations(void);
bool screen_take_display(ssd1681_handle_t display, unsigned updates, bool analog);
