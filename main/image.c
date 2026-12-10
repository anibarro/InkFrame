#include "image.h"
#include "tjpgd.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
static void *big_alloc(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
static void *fast_alloc(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    return p ? p : big_alloc(n);
}
static void big_free(void *p) { heap_caps_free(p); }
#else
static void *big_alloc(size_t n) { return malloc(n); }
static void *fast_alloc(size_t n) { return malloc(n); }
static void big_free(void *p) { free(p); }
#endif

#define POOL_BYTES 20480          /* TJpgDec work area with the fast Huffman tables */
#define MAX_DECODED (4u << 20)    /* decoded gray pixels kept in PSRAM */

const char *image_status_text(image_status_t status)
{
    switch (status) {
    case IMAGE_OK: return "OK";
    case IMAGE_NO_MEMORY: return "OUT OF MEMORY";
    case IMAGE_UNSUPPORTED: return "PROGRESSIVE OR UNUSUAL JPEG";
    default: return "NOT A READABLE JPEG";
    }
}

/* ---- EXIF orientation ---- */

static unsigned get16(const uint8_t *p, bool le) { return le ? p[0] | p[1] << 8 : p[0] << 8 | p[1]; }
static uint32_t get32(const uint8_t *p, bool le)
{
    return le ? (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24
              : (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3];
}

unsigned image_exif_orientation(const uint8_t *d, size_t size)
{
    if (size < 4 || d[0] != 0xff || d[1] != 0xd8) return 1;
    size_t at = 2;
    while (at + 4 <= size && d[at] == 0xff) {
        const unsigned marker = d[at + 1], length = get16(d + at + 2, false);
        if (marker == 0xda || marker == 0xd9 || length < 2) break; /* image data: no EXIF before it */
        const uint8_t *s = d + at + 4;
        const size_t n = length - 2;
        if (marker == 0xe1 && at + 4 + n <= size && n >= 14 && !memcmp(s, "Exif\0\0", 6)) {
            const uint8_t *tiff = s + 6;
            const size_t tiff_size = n - 6;
            const bool le = tiff[0] == 'I' && tiff[1] == 'I';
            if (!le && !(tiff[0] == 'M' && tiff[1] == 'M')) return 1;
            const uint32_t ifd = get32(tiff + 4, le);
            if ((size_t)ifd + 2 > tiff_size) return 1;
            const unsigned entries = get16(tiff + ifd, le);
            for (unsigned i = 0; i < entries; ++i) {
                const size_t e = ifd + 2 + (size_t)i * 12;
                if (e + 12 > tiff_size) return 1;
                if (get16(tiff + e, le) == 0x0112) {
                    const unsigned value = get16(tiff + e + 8, le);
                    return value >= 1 && value <= 8 ? value : 1;
                }
            }
            return 1;
        }
        at += 2 + length;
    }
    return 1;
}

/* ---- JPEG decode ---- */

typedef struct {
    image_read_t read;
    void *ctx;
    uint8_t *pixels;
    unsigned w, h; /* allocated size; writes outside it are dropped */
} decoder_t;

static size_t input(JDEC *jd, uint8_t *buf, size_t n)
{
    decoder_t *d = jd->device;
    return d->read(d->ctx, buf, n);
}

static int output(JDEC *jd, void *bitmap, JRECT *r)
{
    decoder_t *d = jd->device;
    const uint8_t *src = bitmap;
    const unsigned rw = r->right - r->left + 1u;
    for (unsigned y = r->top; y <= r->bottom; ++y, src += rw) {
        if (y >= d->h) continue;
        const unsigned n = r->left >= d->w ? 0 : (r->right < d->w ? rw : d->w - r->left);
        memcpy(d->pixels + (size_t)y * d->w + r->left, src, n);
    }
    return 1;
}

/* Upright (u, v) to stored (x, y) for an EXIF orientation. */
static inline void stored(unsigned o, unsigned w, unsigned h, unsigned u, unsigned v, unsigned *x, unsigned *y)
{
    switch (o) {
    case 2: *x = w - 1 - u; *y = v; break;
    case 3: *x = w - 1 - u; *y = h - 1 - v; break;
    case 4: *x = u; *y = h - 1 - v; break;
    case 5: *x = v; *y = u; break;
    case 6: *x = v; *y = h - 1 - u; break;
    case 7: *x = w - 1 - v; *y = h - 1 - u; break;
    case 8: *x = w - 1 - v; *y = u; break;
    default: *x = u; *y = v; break;
    }
}

/* Box filter from the decoded picture into the square, cropping or letterboxing. */
static void resample(const uint8_t *src, unsigned w, unsigned h, unsigned o, bool whole, uint8_t *out)
{
    const bool turned = o >= 5;
    const double ow = turned ? h : w, oh = turned ? w : h;
    const double sx = IMAGE_SIZE / ow, sy = IMAGE_SIZE / oh;
    const double s = whole ? fmin(sx, sy) : fmax(sx, sy);
    /* Output rectangle covered by the picture and the source point at its top-left corner. */
    const double cover_w = ow * s, cover_h = oh * s;
    const double off_x = (IMAGE_SIZE - cover_w) / 2, off_y = (IMAGE_SIZE - cover_h) / 2;
    memset(out, 255, IMAGE_PIXELS);
    for (unsigned Y = 0; Y < IMAGE_SIZE; ++Y) {
        const double v0 = (Y - off_y) / s, v1 = (Y + 1 - off_y) / s;
        if (v1 <= 0 || v0 >= oh) continue;
        int a0 = (int)floor(v0), a1 = (int)ceil(v1);
        if (a0 < 0) a0 = 0;
        if (a1 > (int)oh) a1 = (int)oh;
        if (a1 <= a0) a1 = a0 + 1;
        for (unsigned X = 0; X < IMAGE_SIZE; ++X) {
            const double u0 = (X - off_x) / s, u1 = (X + 1 - off_x) / s;
            if (u1 <= 0 || u0 >= ow) continue;
            int b0 = (int)floor(u0), b1 = (int)ceil(u1);
            if (b0 < 0) b0 = 0;
            if (b1 > (int)ow) b1 = (int)ow;
            if (b1 <= b0) b1 = b0 + 1;
            unsigned sum = 0, count = 0;
            for (int v = a0; v < a1; ++v)
                for (int u = b0; u < b1; ++u) {
                    unsigned x, y;
                    stored(o, w, h, (unsigned)u, (unsigned)v, &x, &y);
                    sum += src[(size_t)y * w + x];
                    ++count;
                }
            out[Y * IMAGE_SIZE + X] = (uint8_t)((sum + count / 2) / count);
        }
    }
}

image_status_t image_decode_jpeg(image_read_t read, void *ctx, unsigned orientation, bool whole,
                                 uint8_t *gray, unsigned *width, unsigned *height)
{
    void *pool = fast_alloc(POOL_BYTES);
    if (!pool) return IMAGE_NO_MEMORY;
    JDEC jd;
    decoder_t d = {.read = read, .ctx = ctx};
    image_status_t status = IMAGE_OK;
    JRESULT r = jd_prepare(&jd, input, pool, POOL_BYTES, &d);
    if (r != JDR_OK) {
        status = r == JDR_MEM1 || r == JDR_MEM2 ? IMAGE_NO_MEMORY : r == JDR_FMT3 ? IMAGE_UNSUPPORTED : IMAGE_BAD;
        goto done;
    }
    if (width) *width = jd.width;
    if (height) *height = jd.height;
    const bool turned = orientation >= 5;
    const unsigned ow = turned ? jd.height : jd.width, oh = turned ? jd.width : jd.height;
    /* Smallest decode that still has at least one source pixel per panel pixel along the axis that matters. */
    const unsigned need = whole ? (ow > oh ? ow : oh) : (ow < oh ? ow : oh);
    unsigned scale = 0;
    while (scale < 3 && (need >> (scale + 1)) >= IMAGE_SIZE) ++scale;
    /* The decoder rounds partial blocks up; whole pixels of the scaled picture are width >> scale. */
    d.w = (jd.width + (1u << scale) - 1) >> scale;
    d.h = (jd.height + (1u << scale) - 1) >> scale;
    if ((size_t)d.w * d.h > MAX_DECODED) { status = IMAGE_UNSUPPORTED; goto done; }
    d.pixels = big_alloc((size_t)d.w * d.h);
    if (!d.pixels) { status = IMAGE_NO_MEMORY; goto done; }
    memset(d.pixels, 255, (size_t)d.w * d.h);
    r = jd_decomp(&jd, output, (uint8_t)scale);
    if (r != JDR_OK) { status = r == JDR_FMT3 ? IMAGE_UNSUPPORTED : IMAGE_BAD; goto done; }
    const unsigned full_w = jd.width >> scale ? jd.width >> scale : 1, full_h = jd.height >> scale ? jd.height >> scale : 1;
    if (full_w != d.w) {
        /* Drop the rounded-up column so the edge has no blank line: compact rows to full_w. */
        for (unsigned y = 1; y < full_h; ++y) memmove(d.pixels + (size_t)y * full_w, d.pixels + (size_t)y * d.w, full_w);
    }
    resample(d.pixels, full_w, full_h, orientation, whole, gray);
done:
    big_free(d.pixels);
    big_free(pool);
    return status;
}

/* ---- Tone ---- */

void image_enhance(uint8_t *g)
{
    unsigned histogram[256] = {0};
    for (unsigned i = 0; i < IMAGE_PIXELS; ++i) ++histogram[g[i]];
    /* 0.5 % at each end may clip: specular highlights and deep shadows should not set the range. */
    const unsigned cut = IMAGE_PIXELS / 200;
    unsigned lo = 0, hi = 255, acc = 0;
    for (acc = 0; lo < 255 && (acc += histogram[lo]) <= cut; ++lo) {}
    for (acc = 0; hi > 0 && (acc += histogram[hi]) <= cut; --hi) {}
    uint8_t map[256];
    for (unsigned v = 0; v < 256; ++v) {
        int m = v;
        if (hi > lo + 24) m = ((int)v - (int)lo) * 255 / (int)(hi - lo);
        map[v] = (uint8_t)(m < 0 ? 0 : m > 255 ? 255 : m);
    }
    for (unsigned i = 0; i < IMAGE_PIXELS; ++i) g[i] = map[g[i]];
    /* Unsharp mask, 3x3 box blur, amount 0.6. */
    uint8_t *copy = big_alloc(IMAGE_PIXELS);
    if (!copy) return;
    memcpy(copy, g, IMAGE_PIXELS);
    for (int y = 1; y < IMAGE_SIZE - 1; ++y)
        for (int x = 1; x < IMAGE_SIZE - 1; ++x) {
            int sum = 0;
            for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx) sum += copy[(y + dy) * IMAGE_SIZE + x + dx];
            const int v = copy[y * IMAGE_SIZE + x];
            const int s = v + (v * 9 - sum) * 6 / 90;
            g[y * IMAGE_SIZE + x] = (uint8_t)(s < 0 ? 0 : s > 255 ? 255 : s);
        }
    big_free(copy);
}

/* ---- Dither ---- */

static float linear[256];
static void linear_table(void)
{
    if (linear[255] > 0) return;
    for (unsigned v = 0; v < 256; ++v) {
        const float c = v / 255.0f;
        linear[v] = c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);
    }
}

/* Serpentine Floyd-Steinberg onto `count` reflectance levels; codes[i] is written per pixel. */
static void diffuse(const uint8_t *gray, const float *levels, unsigned count, uint8_t *codes)
{
    linear_table();
    float rows[2][IMAGE_SIZE + 2] = {{0}};
    for (int y = 0; y < IMAGE_SIZE; ++y) {
        float *cur = rows[y & 1] + 1, *next = rows[!(y & 1)] + 1;
        memset(next - 1, 0, sizeof(rows[0]));
        const bool right = !(y & 1);
        for (int i = 0; i < IMAGE_SIZE; ++i) {
            const int x = right ? i : IMAGE_SIZE - 1 - i, step = right ? 1 : -1;
            float v = linear[gray[y * IMAGE_SIZE + x]] + cur[x];
            if (v < -0.5f) v = -0.5f;
            if (v > 1.5f) v = 1.5f;
            unsigned best = 0;
            for (unsigned k = 1; k < count; ++k) if (fabsf(v - levels[k]) < fabsf(v - levels[best])) best = k;
            codes[y * IMAGE_SIZE + x] = (uint8_t)best;
            const float e = v - levels[best];
            cur[x + step] += e * 7 / 16;
            next[x - step] += e * 3 / 16;
            next[x] += e * 5 / 16;
            next[x + step] += e * 1 / 16;
        }
    }
}

void image_dither_bw(const uint8_t *gray, uint8_t *panel)
{
    uint8_t *codes = big_alloc(IMAGE_PIXELS);
    if (!codes) { memset(panel, 0xff, IMAGE_BW_BYTES); return; }
    static const float levels[2] = {0.0f, 1.0f}; /* code 1 = white, as the panel's bit */
    diffuse(gray, levels, 2, codes);
    memset(panel, 0, IMAGE_BW_BYTES);
    for (unsigned i = 0; i < IMAGE_PIXELS; ++i) if (codes[i]) panel[i / 8] |= (uint8_t)(0x80u >> (i % 8));
    big_free(codes);
}

void image_dither_gray(const uint8_t *gray, uint8_t *packed, float dark, float light)
{
    uint8_t *codes = big_alloc(IMAGE_PIXELS);
    if (!codes) { memset(packed, 0, IMAGE_GRAY_BYTES); return; }
    const float levels[4] = {1.0f, light, dark, 0.0f}; /* index = panel code: 0 white .. 3 black */
    diffuse(gray, levels, 4, codes);
    memset(packed, 0, IMAGE_GRAY_BYTES);
    for (unsigned i = 0; i < IMAGE_PIXELS; ++i) packed[i / 4] |= (uint8_t)(codes[i] << ((i % 4) * 2));
    big_free(codes);
}
