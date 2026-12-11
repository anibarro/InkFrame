#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Drawing on the 1bpp panel frame: 200x200, 25 bytes a row, most significant bit leftmost, 1 = white. */
#define DRAW_SIZE 200
#define DRAW_ROW_BYTES 25

void draw_pixel(uint8_t *frame, int x, int y, bool black);
void draw_fill(uint8_t *frame, bool black);
void draw_rect(uint8_t *frame, int x, int y, int w, int h, bool black);
/* 5x7 glyphs on a 6x8 grid at `scale`; lower case is drawn as upper case. Clipped to the panel. */
void draw_text(uint8_t *frame, int x, int y, const char *text, unsigned scale, bool black);
int draw_text_width(const char *text, unsigned scale);
void draw_text_centered(uint8_t *frame, int y, const char *text, unsigned scale, bool black);
/* Copies text into out, cut with ".." so it is at most max_chars long. */
void draw_fit(char *out, size_t size, const char *text, unsigned max_chars);
