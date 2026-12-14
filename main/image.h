#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Photo pipeline, independent of ESP-IDF so it runs in the host tests: JPEG or PNG to a
 * 200x200 8-bit gray picture (0 black, 255 white), then enhanced and dithered for the panel. */
#define IMAGE_SIZE 200
#define IMAGE_PIXELS (IMAGE_SIZE * IMAGE_SIZE)
#define IMAGE_BW_BYTES (IMAGE_PIXELS / 8)    /* panel rows: MSB leftmost, 1 = white */
#define IMAGE_GRAY_BYTES (IMAGE_PIXELS / 4)  /* 4 pixels a byte, leftmost in the low bits, 0 white .. 3 black */
#define IMAGE_HEAD_BYTES 65536               /* enough of the file start to find the EXIF orientation */

typedef enum {
    IMAGE_OK, IMAGE_NO_MEMORY, IMAGE_UNSUPPORTED, IMAGE_BAD,
    IMAGE_PNG_UNSUPPORTED, IMAGE_PNG_BAD, IMAGE_TOO_BIG,
} image_status_t;

/* Reads up to len bytes into buf, or skips them when buf is NULL; returns how many. */
typedef size_t (*image_read_t)(void *ctx, uint8_t *buf, size_t len);

/* EXIF orientation (1..8) from the start of a JPEG file; 1 when absent or unreadable. */
unsigned image_exif_orientation(const uint8_t *data, size_t size);

/* Decodes, turns upright and scales to IMAGE_SIZE square: whole letterboxes on white, otherwise the
 * picture is cropped to fill. Baseline only (TJpgDec): progressive JPEGs give IMAGE_UNSUPPORTED. */
image_status_t image_decode_jpeg(image_read_t read, void *ctx, unsigned orientation, bool whole,
                                 uint8_t *gray, unsigned *width, unsigned *height);

/* Same for a progressive JPEG (what image_decode_jpeg refuses), from the start of the file again: the
 * luma only, at the reduced size the panel needs, so even a large photo takes little memory. */
image_status_t image_decode_jpeg_progressive(image_read_t read, void *ctx, unsigned orientation, bool whole,
                                             uint8_t *gray, unsigned *width, unsigned *height);

/* Same for a PNG: any colour type and bit depth, transparency laid on white. Interlaced PNGs give
 * IMAGE_PNG_UNSUPPORTED, and pictures too large for memory IMAGE_TOO_BIG. */
image_status_t image_decode_png(image_read_t read, void *ctx, bool whole, uint8_t *gray, unsigned *width,
                                unsigned *height);

/* A picture made of the panel's own shades, as InkFrame Studio saves them: 0 black, 85 dark gray,
 * 170 light gray and 255 white (a little off is fine). Such a picture is shown as it is, without
 * enhancing or dithering: in black and white when it has only black and white, else in four grays. */
typedef enum { IMAGE_EXACT_NONE, IMAGE_EXACT_BW, IMAGE_EXACT_GRAY } image_exact_t;
image_exact_t image_exact(const uint8_t *gray);
/* Packs an exact picture: IMAGE_EXACT_BW into panel rows, IMAGE_EXACT_GRAY into four-gray codes. */
void image_pack_exact(const uint8_t *gray, image_exact_t exact, uint8_t *out);

/* Stretches the levels to the full range and sharpens, which a 200 pixel e-paper picture needs. */
void image_enhance(uint8_t *gray);

/* Error diffusion in linear reflectance, the way neighbouring dots mix on the panel. */
void image_dither_bw(const uint8_t *gray, uint8_t *panel);
/* Four levels: black, the panel's dark and light grays (reflectance 0..1), white. */
void image_dither_gray(const uint8_t *gray, uint8_t *packed, float dark, float light);
#define IMAGE_DARK_GRAY 0.12f
#define IMAGE_LIGHT_GRAY 0.42f

const char *image_status_text(image_status_t status);
