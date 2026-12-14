#include "image.h"
#include "tjpgd.h"
#include <math.h>
#include <stdint.h>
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
    case IMAGE_PNG_UNSUPPORTED: return "INTERLACED PNG";
    case IMAGE_PNG_BAD: return "NOT A READABLE PNG";
    case IMAGE_TOO_BIG: return "PICTURE TOO LARGE";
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

/* ---- Progressive JPEG (luma only, reduced) ----
 *
 * TJpgDec reads only baseline JPEGs; phones send progressive ones too (WhatsApp saves every photo that way).
 * A progressive file holds the whole picture's coefficients until its last scan, so this decoder keeps only
 * what a 200 pixel panel can use: the luma component, and of each 8x8 block only the k x k lowest
 * frequencies (k = 1, 2, 4 or 8, the smallest that still gives one source pixel per panel pixel), which an
 * inverse DCT of size k turns into k x k pixels. Colour scans are skipped or read and dropped. Successive
 * approximation needs to know which coefficients are already nonzero, so each block also keeps a 64-bit
 * mask of those, kept or not. */

#define PROG_MAX_BLOCKS (1u << 19) /* 33 megapixels of luma */

typedef struct {
    uint8_t bits[17];      /* codes of each length 1..16 */
    uint8_t vals[256];
    int32_t maxcode[18];   /* largest code of each length, -1 if none */
    int32_t valptr[17];    /* index in vals of the first code of each length */
    int32_t mincode[17];
    bool defined;
} prog_huff_t;

typedef struct {
    uint8_t id, h, v, tq;
    unsigned bw, bh;       /* blocks across and down for this component alone */
    int dc_pred;
} prog_comp_t;

typedef struct {
    image_read_t read;
    void *ctx;
    uint8_t buf[4096];
    size_t pos, len;
    bool eof;
    /* entropy-coded data */
    uint32_t bit_buf;
    int bit_count;
    int marker;            /* a marker met inside entropy-coded data, -1 if none */
    uint16_t qt[4][64];    /* natural order */
    prog_huff_t dc[4], ac[4];
    prog_comp_t comp[4];
    unsigned ncomp, width, height, hmax, vmax, mcux, mcuy, restart;
    unsigned k;            /* kept frequencies per axis */
    unsigned ybw, ybh;     /* luma blocks stored: padded to whole MCUs */
    int16_t *coef;         /* luma, k*k per block */
    uint64_t *nonzero;     /* luma, per block, bit = natural index */
    unsigned eobrun;
    bool frame;
} prog_t;

static const uint8_t ZIGZAG[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

static int prog_byte(prog_t *p)
{
    if (p->pos == p->len) {
        if (p->eof) return -1;
        p->len = p->read(p->ctx, p->buf, sizeof(p->buf));
        p->pos = 0;
        if (!p->len) { p->eof = true; return -1; }
    }
    return p->buf[p->pos++];
}

static int prog_u16(prog_t *p)
{
    const int a = prog_byte(p), b = prog_byte(p);
    return a < 0 || b < 0 ? -1 : a << 8 | b;
}

static bool prog_skip(prog_t *p, unsigned n)
{
    while (n--)
        if (prog_byte(p) < 0) return false;
    return true;
}

/* Entropy-coded bits, most significant first; stuffed zero bytes dropped; at a marker, zeros. */
static void prog_fill(prog_t *p)
{
    while (p->bit_count <= 24) {
        int c = 0;
        if (p->marker < 0) {
            c = prog_byte(p);
            if (c < 0) { p->marker = 0xd9; c = 0; } /* a cut-off file ends like one that is complete */
            else if (c == 0xff) {
                int n = prog_byte(p);
                while (n == 0xff) n = prog_byte(p);
                if (n != 0) { p->marker = n < 0 ? 0xd9 : n; c = 0; }
            }
        }
        p->bit_buf |= (uint32_t)c << (24 - p->bit_count);
        p->bit_count += 8;
    }
}

static unsigned prog_bits(prog_t *p, unsigned n)
{
    if (!n) return 0;
    prog_fill(p);
    const unsigned v = p->bit_buf >> (32 - n);
    p->bit_buf <<= n;
    p->bit_count -= (int)n;
    return v;
}

static int prog_extend(unsigned v, unsigned s) { return s && v < (1u << (s - 1)) ? (int)v - (int)(1u << s) + 1 : (int)v; }

static int prog_decode(prog_t *p, const prog_huff_t *h)
{
    if (!h->defined) return -1;
    int32_t code = 0;
    for (unsigned len = 1; len <= 16; ++len) {
        code = code << 1 | (int32_t)prog_bits(p, 1);
        if (h->maxcode[len] >= 0 && code <= h->maxcode[len] && code >= h->mincode[len])
            return h->vals[h->valptr[len] + code - h->mincode[len]];
    }
    return -1;
}

static bool prog_dht(prog_t *p, unsigned len)
{
    while (len > 17) {
        const int tc_th = prog_byte(p);
        if (tc_th < 0 || (tc_th & 15) > 3 || tc_th >> 4 > 1) return false;
        prog_huff_t *h = tc_th >> 4 ? &p->ac[tc_th & 15] : &p->dc[tc_th & 15];
        unsigned total = 0;
        for (unsigned i = 1; i <= 16; ++i) {
            const int b = prog_byte(p);
            if (b < 0) return false;
            h->bits[i] = (uint8_t)b;
            total += (unsigned)b;
        }
        if (total > 256 || 17 + total > len) return false;
        for (unsigned i = 0; i < total; ++i) {
            const int v = prog_byte(p);
            if (v < 0) return false;
            h->vals[i] = (uint8_t)v;
        }
        int32_t code = 0, index = 0;
        for (unsigned l = 1; l <= 16; ++l) {
            h->valptr[l] = index;
            h->mincode[l] = code;
            code += h->bits[l];
            index += h->bits[l];
            h->maxcode[l] = h->bits[l] ? code - 1 : -1;
            if (code > (1 << l)) return false;
            code <<= 1;
        }
        h->defined = true;
        len -= 17 + total;
    }
    return len == 0;
}

static bool prog_dqt(prog_t *p, unsigned len)
{
    while (len > 0) {
        const int pq_tq = prog_byte(p);
        if (pq_tq < 0 || (pq_tq & 15) > 3) return false;
        const bool wide = pq_tq >> 4;
        if (len < 1 + 64u * (wide ? 2 : 1)) return false;
        for (unsigned i = 0; i < 64; ++i) {
            const int q = wide ? prog_u16(p) : prog_byte(p);
            if (q < 0) return false;
            p->qt[pq_tq & 15][ZIGZAG[i]] = (uint16_t)q;
        }
        len -= 1 + 64u * (wide ? 2 : 1);
    }
    return true;
}

static image_status_t prog_sof(prog_t *p, unsigned len, unsigned orientation, bool whole)
{
    if (len < 6) return IMAGE_BAD;
    const int precision = prog_byte(p), h = prog_u16(p), w = prog_u16(p), n = prog_byte(p);
    if (precision != 8 || h <= 0 || w <= 0 || (n != 1 && n != 3) || len != 6 + 3u * (unsigned)n) return precision == 8 ? IMAGE_BAD : IMAGE_UNSUPPORTED;
    p->width = (unsigned)w;
    p->height = (unsigned)h;
    p->ncomp = (unsigned)n;
    p->hmax = p->vmax = 1;
    for (unsigned i = 0; i < p->ncomp; ++i) {
        const int id = prog_byte(p), hv = prog_byte(p), tq = prog_byte(p);
        if (id < 0 || hv < 0 || tq < 0 || (hv >> 4) < 1 || (hv >> 4) > 4 || (hv & 15) < 1 || (hv & 15) > 4 || tq > 3) return IMAGE_BAD;
        p->comp[i] = (prog_comp_t){.id = (uint8_t)id, .h = (uint8_t)(hv >> 4), .v = (uint8_t)(hv & 15), .tq = (uint8_t)tq};
        if (p->comp[i].h > p->hmax) p->hmax = p->comp[i].h;
        if (p->comp[i].v > p->vmax) p->vmax = p->comp[i].v;
    }
    /* Luma at full resolution, as every camera and app writes it. */
    if (p->comp[0].h != p->hmax || p->comp[0].v != p->vmax) return IMAGE_UNSUPPORTED;
    p->mcux = (p->width + 8 * p->hmax - 1) / (8 * p->hmax);
    p->mcuy = (p->height + 8 * p->vmax - 1) / (8 * p->vmax);
    for (unsigned i = 0; i < p->ncomp; ++i) {
        prog_comp_t *c = &p->comp[i];
        const unsigned cw = (p->width * c->h + p->hmax - 1) / p->hmax, ch = (p->height * c->v + p->vmax - 1) / p->vmax;
        c->bw = (cw + 7) / 8;
        c->bh = (ch + 7) / 8;
    }
    p->ybw = p->mcux * p->comp[0].h;
    p->ybh = p->mcuy * p->comp[0].v;
    if ((size_t)p->ybw * p->ybh > PROG_MAX_BLOCKS) return IMAGE_TOO_BIG;
    const bool turned = orientation >= 5;
    const unsigned ow = turned ? p->height : p->width, oh = turned ? p->width : p->height;
    const unsigned need = whole ? (ow > oh ? ow : oh) : (ow < oh ? ow : oh);
    p->k = 1;
    while (p->k < 8 && need * p->k / 8 < IMAGE_SIZE) p->k *= 2;
    const size_t blocks = (size_t)p->ybw * p->ybh;
    p->coef = big_alloc(blocks * p->k * p->k * sizeof(int16_t));
    p->nonzero = big_alloc(blocks * sizeof(uint64_t));
    if (!p->coef || !p->nonzero) return IMAGE_NO_MEMORY;
    memset(p->coef, 0, blocks * p->k * p->k * sizeof(int16_t));
    memset(p->nonzero, 0, blocks * sizeof(uint64_t));
    p->frame = true;
    return IMAGE_OK;
}

/* The kept coefficient at natural index z of a luma block, or NULL when it is not kept. */
static inline int16_t *prog_kept(prog_t *p, size_t block, unsigned z)
{
    const unsigned row = z >> 3, col = z & 7;
    return row < p->k && col < p->k ? p->coef + block * p->k * p->k + row * p->k + col : NULL;
}

/* One block of one scan. luma_block is the luma block index, or SIZE_MAX for a component we drop. */
static bool prog_block(prog_t *p, prog_comp_t *c, const prog_huff_t *dct, const prog_huff_t *act, size_t luma_block,
                       unsigned ss, unsigned se, unsigned ah, unsigned al)
{
    const bool keep = luma_block != SIZE_MAX;
    if (ss == 0) { /* DC */
        if (ah == 0) {
            const int t = prog_decode(p, dct);
            if (t < 0 || t > 11) return false;
            c->dc_pred += prog_extend(prog_bits(p, (unsigned)t), (unsigned)t);
            if (keep) {
                const int v = (int)((unsigned)c->dc_pred << al);
                *prog_kept(p, luma_block, 0) = (int16_t)v;
                if (v) p->nonzero[luma_block] |= 1;
            }
        } else if (prog_bits(p, 1) && keep) {
            int16_t *dc = prog_kept(p, luma_block, 0);
            *dc = (int16_t)(*dc | (1 << al));
            p->nonzero[luma_block] |= 1;
        }
        return true;
    }
    if (!keep) return false; /* AC scans of a dropped component are skipped whole, never decoded */
    uint64_t *nz = &p->nonzero[luma_block];
    if (ah == 0) { /* AC, first pass */
        if (p->eobrun) { --p->eobrun; return true; }
        for (unsigned k = ss; k <= se;) {
            const int rs = prog_decode(p, act);
            if (rs < 0) return false;
            const unsigned r = (unsigned)rs >> 4, s = (unsigned)rs & 15;
            if (s == 0) {
                if (r < 15) {
                    p->eobrun = (1u << r) - 1 + prog_bits(p, r);
                    break;
                }
                k += 16;
                continue;
            }
            k += r;
            if (k > 63) return false;
            const unsigned z = ZIGZAG[k++];
            const int v = (int)((unsigned)prog_extend(prog_bits(p, s), s) << al);
            int16_t *kept = prog_kept(p, luma_block, z);
            if (kept) *kept = (int16_t)v;
            if (v) *nz |= (uint64_t)1 << z;
        }
        return true;
    }
    /* AC, refinement: a correction bit for each coefficient already nonzero, new ones of +-1 << al. */
    const int bit = 1 << al;
    unsigned k = ss;
    if (p->eobrun == 0) {
        while (k <= se) {
            const int rs = prog_decode(p, act);
            if (rs < 0) return false;
            int r = rs >> 4, s = rs & 15;
            if (s == 0) {
                if (r < 15) {
                    p->eobrun = (1u << r) + prog_bits(p, (unsigned)r);
                    r = 64; /* the rest of this block only gets corrections */
                }
            } else {
                if (s != 1) return false;
                s = prog_bits(p, 1) ? bit : -bit;
            }
            while (k <= se) {
                const unsigned z = ZIGZAG[k++];
                if (*nz >> z & 1) {
                    int16_t *kept = prog_kept(p, luma_block, z);
                    if (prog_bits(p, 1) && kept && !(*kept & bit)) *kept = (int16_t)(*kept + (*kept >= 0 ? bit : -bit));
                } else {
                    if (r == 0) {
                        int16_t *kept = prog_kept(p, luma_block, z);
                        if (kept) *kept = (int16_t)s;
                        if (s) *nz |= (uint64_t)1 << z;
                        break;
                    }
                    --r;
                }
            }
            if (p->eobrun) { --p->eobrun; return true; }
        }
        return true;
    }
    for (; k <= se; ++k) {
        const unsigned z = ZIGZAG[k];
        if (*nz >> z & 1) {
            int16_t *kept = prog_kept(p, luma_block, z);
            if (prog_bits(p, 1) && kept && !(*kept & bit)) *kept = (int16_t)(*kept + (*kept >= 0 ? bit : -bit));
        }
    }
    --p->eobrun;
    return true;
}

/* Bytes up to the next marker, whose code is returned (-1 at the end of the file). */
static int prog_next_marker(prog_t *p)
{
    if (p->marker >= 0) {
        const int m = p->marker;
        p->marker = -1;
        return m;
    }
    for (;;) {
        int c = prog_byte(p);
        if (c < 0) return -1;
        if (c != 0xff) continue;
        do c = prog_byte(p);
        while (c == 0xff);
        if (c < 0) return -1;
        if (c != 0) return c;
    }
}

static void prog_reset_bits(prog_t *p)
{
    p->bit_buf = 0;
    p->bit_count = 0;
    p->eobrun = 0;
    for (unsigned i = 0; i < p->ncomp; ++i) p->comp[i].dc_pred = 0;
}

/* Restart marker between intervals: drop the leftover bits and step over it. */
static void prog_restart(prog_t *p)
{
    const int m = prog_next_marker(p);
    if (m >= 0 && (m < 0xd0 || m > 0xd7)) p->marker = m; /* not a restart: leave it for the caller */
    prog_reset_bits(p);
}

/* Returns the marker that follows the scan, or -1/-2 for an error. */
static int prog_scan(prog_t *p, unsigned len)
{
    const int ns = prog_byte(p);
    if (ns < 1 || ns > 4 || len != 4 + 2u * (unsigned)ns) return -2;
    prog_comp_t *sc[4];
    const prog_huff_t *dct[4], *act[4];
    for (int i = 0; i < ns; ++i) {
        const int id = prog_byte(p), t = prog_byte(p);
        if (id < 0 || t < 0 || (t >> 4) > 3 || (t & 15) > 3) return -2;
        sc[i] = NULL;
        for (unsigned j = 0; j < p->ncomp; ++j)
            if (p->comp[j].id == id) sc[i] = &p->comp[j];
        if (!sc[i]) return -2;
        dct[i] = &p->dc[t >> 4];
        act[i] = &p->ac[t & 15];
    }
    const int ss = prog_byte(p), se = prog_byte(p), a = prog_byte(p);
    if (ss < 0 || se < 0 || a < 0 || ss > 63 || se > 63 || se < ss || (ss == 0 && se != 0) || (ss > 0 && ns != 1)) return -2;
    const unsigned ah = (unsigned)a >> 4, al = (unsigned)a & 15;
    if (al > 13) return -2;
    p->marker = -1;
    prog_reset_bits(p);
    const bool luma_only = ns == 1 && sc[0] == &p->comp[0];
    if (ss > 0 && !luma_only) return prog_next_marker(p); /* a colour AC scan: nothing we keep */
    unsigned count = 0;
    if (ns == 1) {
        prog_comp_t *c = sc[0];
        for (unsigned by = 0; by < c->bh; ++by)
            for (unsigned bx = 0; bx < c->bw; ++bx) {
                if (p->restart && count && count % p->restart == 0) prog_restart(p);
                ++count;
                const size_t lb = c == &p->comp[0] ? (size_t)by * p->ybw + bx : SIZE_MAX;
                if (!prog_block(p, c, dct[0], act[0], lb, (unsigned)ss, (unsigned)se, ah, al)) return -2;
            }
    } else {
        for (unsigned my = 0; my < p->mcuy; ++my)
            for (unsigned mx = 0; mx < p->mcux; ++mx) {
                if (p->restart && count && count % p->restart == 0) prog_restart(p);
                ++count;
                for (int i = 0; i < ns; ++i) {
                    prog_comp_t *c = sc[i];
                    for (unsigned v = 0; v < c->v; ++v)
                        for (unsigned h = 0; h < c->h; ++h) {
                            const size_t lb = c == &p->comp[0] ? (size_t)(my * c->v + v) * p->ybw + mx * c->h + h : SIZE_MAX;
                            if (!prog_block(p, c, dct[i], act[i], lb, (unsigned)ss, (unsigned)se, ah, al)) return -2;
                        }
                }
            }
    }
    return prog_next_marker(p);
}

/* Inverse DCT of the kept k x k corner, giving k x k pixels: the 8x8 picture averaged over (8/k)^2 cells. */
static void prog_render(prog_t *p, uint8_t *out, unsigned out_w)
{
    const unsigned k = p->k;
    float basis[8][8]; /* basis[x][u] = C(u) cos((2x+1) u pi / 2k) */
    for (unsigned x = 0; x < k; ++x)
        for (unsigned u = 0; u < k; ++u)
            basis[x][u] = (u ? 1.0f : 0.70710678f) * cosf((float)((2 * x + 1) * u) * 3.14159265f / (float)(2 * k));
    const uint16_t *q = p->qt[p->comp[0].tq];
    for (unsigned by = 0; by < p->ybh; ++by)
        for (unsigned bx = 0; bx < p->ybw; ++bx) {
            const int16_t *c = p->coef + ((size_t)by * p->ybw + bx) * k * k;
            float f[8][8], t[8][8];
            for (unsigned v = 0; v < k; ++v)
                for (unsigned u = 0; u < k; ++u) f[v][u] = (float)c[v * k + u] * q[v * 8 + u];
            for (unsigned v = 0; v < k; ++v) /* rows: frequency u to position x */
                for (unsigned x = 0; x < k; ++x) {
                    float s = 0;
                    for (unsigned u = 0; u < k; ++u) s += basis[x][u] * f[v][u];
                    t[v][x] = s;
                }
            for (unsigned y = 0; y < k; ++y)
                for (unsigned x = 0; x < k; ++x) {
                    float s = 0;
                    for (unsigned v = 0; v < k; ++v) s += basis[y][v] * t[v][x];
                    const float pixel = s / 4.0f + 128.0f;
                    out[(size_t)(by * k + y) * out_w + bx * k + x] = pixel <= 0 ? 0 : pixel >= 255 ? 255 : (uint8_t)(pixel + 0.5f);
                }
        }
}

image_status_t image_decode_jpeg_progressive(image_read_t read, void *ctx, unsigned orientation, bool whole,
                                             uint8_t *gray, unsigned *width, unsigned *height)
{
    prog_t *p = big_alloc(sizeof(prog_t));
    if (!p) return IMAGE_NO_MEMORY;
    memset(p, 0, sizeof(*p));
    p->read = read;
    p->ctx = ctx;
    p->marker = -1;
    image_status_t status = IMAGE_BAD;
    uint8_t *pixels = NULL;
    if (prog_byte(p) != 0xff || prog_byte(p) != 0xd8) goto done;
    bool scanned = false;
    int m = prog_next_marker(p);
    for (;;) {
        if (m < 0) { status = scanned ? IMAGE_OK : IMAGE_BAD; break; } /* a cut-off file shows what it has */
        if (m == 0xd9) { status = scanned ? IMAGE_OK : IMAGE_BAD; break; }
        if (m == 0xd8 || (m >= 0xd0 && m <= 0xd7) || m == 0x01) { m = prog_next_marker(p); continue; }
        const int len = prog_u16(p);
        if (len < 2) break;
        const unsigned n = (unsigned)len - 2;
        if (m == 0xc2) {
            if (p->frame) break;
            status = prog_sof(p, n, orientation, whole);
            if (status != IMAGE_OK) goto done;
            status = IMAGE_BAD;
        } else if ((m >= 0xc0 && m <= 0xcf) && m != 0xc4 && m != 0xc8 && m != 0xcc) {
            status = IMAGE_UNSUPPORTED; /* baseline is TJpgDec's; arithmetic, lossless and 12-bit are nobody's */
            goto done;
        } else if (m == 0xc4) {
            if (!prog_dht(p, n)) break;
        } else if (m == 0xdb) {
            if (!prog_dqt(p, n)) break;
        } else if (m == 0xdd) {
            const int ri = prog_u16(p);
            if (n != 2 || ri < 0) break;
            p->restart = (unsigned)ri;
        } else if (m == 0xda) {
            if (!p->frame) break;
            m = prog_scan(p, n);
            if (m == -2) break;
            scanned = true;
            continue;
        } else if (!prog_skip(p, n)) {
            break;
        }
        m = prog_next_marker(p);
    }
    if (status != IMAGE_OK) goto done;
    if (width) *width = p->width;
    if (height) *height = p->height;
    const unsigned out_w = p->ybw * p->k, out_h = p->ybh * p->k;
    pixels = big_alloc((size_t)out_w * out_h);
    if (!pixels) { status = IMAGE_NO_MEMORY; goto done; }
    prog_render(p, pixels, out_w);
    /* The picture without the padding of partial blocks and MCUs. */
    unsigned full_w = (p->width * p->k + 7) / 8, full_h = (p->height * p->k + 7) / 8;
    if (!full_w) full_w = 1;
    if (!full_h) full_h = 1;
    for (unsigned y = 1; y < full_h; ++y) memmove(pixels + (size_t)y * full_w, pixels + (size_t)y * out_w, full_w);
    resample(pixels, full_w, full_h, orientation, whole, gray);
done:
    big_free(pixels);
    if (p) {
        big_free(p->coef);
        big_free(p->nonzero);
    }
    big_free(p);
    return status;
}

/* ---- PNG decode ---- */

/* Inflate (RFC 1951), small rather than fast: a 200x200 picture is a few tens of kilobytes. */
typedef struct {
    const uint8_t *in;
    size_t in_len, in_pos;
    uint32_t bit_buf;
    unsigned bit_count;
    uint8_t *out;
    size_t out_len, out_pos;
    bool error;
} inflater_t;

typedef struct {
    uint16_t count[16];  /* codes of each length */
    uint16_t symbol[288]; /* symbols in canonical order */
} huffman_t;

static unsigned bits(inflater_t *s, unsigned n)
{
    uint32_t v = s->bit_buf;
    while (s->bit_count < n) {
        if (s->in_pos >= s->in_len) { s->error = true; return 0; }
        v |= (uint32_t)s->in[s->in_pos++] << s->bit_count;
        s->bit_count += 8;
    }
    s->bit_buf = v >> n;
    s->bit_count -= n;
    return v & ((1u << n) - 1);
}

/* Returns false for an over-subscribed set of lengths; an incomplete one decodes what it has. */
static bool huffman_build(huffman_t *h, const uint8_t *length, unsigned n)
{
    uint16_t offset[16];
    memset(h->count, 0, sizeof(h->count));
    for (unsigned i = 0; i < n; ++i) h->count[length[i]]++;
    int left = 1;
    for (unsigned len = 1; len < 16; ++len) {
        left = left * 2 - h->count[len];
        if (left < 0) return false;
    }
    offset[1] = 0;
    for (unsigned len = 1; len < 15; ++len) offset[len + 1] = offset[len] + h->count[len];
    for (unsigned i = 0; i < n; ++i)
        if (length[i]) h->symbol[offset[length[i]]++] = (uint16_t)i;
    return true;
}

static int huffman_decode(inflater_t *s, const huffman_t *h)
{
    int code = 0, first = 0, index = 0;
    for (unsigned len = 1; len < 16; ++len) {
        code |= (int)bits(s, 1);
        if (s->error) return -1;
        const int count = h->count[len];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    return -1;
}

static const uint16_t length_base[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                         35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const uint8_t length_extra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const uint16_t distance_base[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385,
                                           513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const uint8_t distance_extra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

static bool inflate_codes(inflater_t *s, const huffman_t *lengths, const huffman_t *distances)
{
    for (;;) {
        int symbol = huffman_decode(s, lengths);
        if (symbol < 0) return false;
        if (symbol < 256) {
            if (s->out_pos >= s->out_len) return false;
            s->out[s->out_pos++] = (uint8_t)symbol;
        } else if (symbol == 256) {
            return true;
        } else {
            symbol -= 257;
            if (symbol >= 29) return false;
            const size_t len = length_base[symbol] + bits(s, length_extra[symbol]);
            const int d = huffman_decode(s, distances);
            if (d < 0 || d >= 30) return false;
            const size_t distance = distance_base[d] + bits(s, distance_extra[d]);
            if (s->error || distance > s->out_pos || len > s->out_len - s->out_pos) return false;
            for (size_t i = 0; i < len; ++i, ++s->out_pos) s->out[s->out_pos] = s->out[s->out_pos - distance];
        }
    }
}

static bool inflate_block_dynamic(inflater_t *s, huffman_t *lengths, huffman_t *distances)
{
    static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    uint8_t length[320];
    const unsigned nlen = bits(s, 5) + 257, ndist = bits(s, 5) + 1, ncode = bits(s, 4) + 4;
    if (s->error || nlen > 286 || ndist > 30) return false;
    memset(length, 0, sizeof(length));
    for (unsigned i = 0; i < ncode; ++i) length[order[i]] = (uint8_t)bits(s, 3);
    if (!huffman_build(lengths, length, 19)) return false;
    for (unsigned i = 0; i < nlen + ndist;) {
        int symbol = huffman_decode(s, lengths);
        if (symbol < 0) return false;
        if (symbol < 16) { length[i++] = (uint8_t)symbol; continue; }
        uint8_t value = 0;
        unsigned repeat;
        if (symbol == 16) {
            if (i == 0) return false;
            value = length[i - 1];
            repeat = 3 + bits(s, 2);
        } else {
            repeat = symbol == 17 ? 3 + bits(s, 3) : 11 + bits(s, 7);
        }
        if (s->error || i + repeat > nlen + ndist) return false;
        while (repeat--) length[i++] = value;
    }
    if (!length[256]) return false; /* no end-of-block code */
    return huffman_build(lengths, length, nlen) && huffman_build(distances, length + nlen, ndist) &&
           inflate_codes(s, lengths, distances);
}

static bool inflate_fixed(inflater_t *s, huffman_t *lengths, huffman_t *distances)
{
    uint8_t length[288];
    unsigned i = 0;
    for (; i < 144; ++i) length[i] = 8;
    for (; i < 256; ++i) length[i] = 9;
    for (; i < 280; ++i) length[i] = 7;
    for (; i < 288; ++i) length[i] = 8;
    huffman_build(lengths, length, 288);
    for (i = 0; i < 30; ++i) length[i] = 5;
    huffman_build(distances, length, 30);
    return inflate_codes(s, lengths, distances);
}

/* A zlib stream, as PNG keeps it; true when it filled the output exactly. */
static bool zlib_inflate(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_len)
{
    if (in_len < 2 || (in[0] & 0x0f) != 8 || (in[0] << 8 | in[1]) % 31 || in[1] & 0x20) return false;
    huffman_t *codes = fast_alloc(2 * sizeof(huffman_t));
    if (!codes) return false;
    inflater_t s = {.in = in, .in_len = in_len, .in_pos = 2, .out = out, .out_len = out_len};
    bool last = false, ok = true;
    while (ok && !last) {
        last = bits(&s, 1);
        const unsigned type = bits(&s, 2);
        if (s.error) { ok = false; break; }
        if (type == 0) {
            s.bit_buf = 0;
            s.bit_count = 0; /* stored: the rest of this byte is padding */
            if (s.in_len - s.in_pos < 4) { ok = false; break; }
            const unsigned len = s.in[s.in_pos] | s.in[s.in_pos + 1] << 8;
            const unsigned check = s.in[s.in_pos + 2] | s.in[s.in_pos + 3] << 8;
            s.in_pos += 4;
            if (len != (~check & 0xffffu) || len > s.in_len - s.in_pos || len > s.out_len - s.out_pos) { ok = false; break; }
            memcpy(s.out + s.out_pos, s.in + s.in_pos, len);
            s.in_pos += len;
            s.out_pos += len;
        } else if (type == 1) {
            ok = inflate_fixed(&s, &codes[0], &codes[1]);
        } else if (type == 2) {
            ok = inflate_block_dynamic(&s, &codes[0], &codes[1]);
        } else {
            ok = false;
        }
    }
    big_free(codes);
    return ok && !s.error && s.out_pos == s.out_len;
}

static void unfilter_row(uint8_t *row, const uint8_t *prev, size_t n, unsigned bpp, unsigned filter)
{
    for (size_t i = 0; i < n; ++i) {
        const int a = i >= bpp ? row[i - bpp] : 0, b = prev ? prev[i] : 0, c = prev && i >= bpp ? prev[i - bpp] : 0;
        int add = 0;
        switch (filter) {
        case 1: add = a; break;
        case 2: add = b; break;
        case 3: add = (a + b) / 2; break;
        case 4: {
            const int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
            add = pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
            break;
        }
        default: break;
        }
        row[i] = (uint8_t)(row[i] + add);
    }
}

#define PNG_MAX_COMPRESSED (2u << 20)
#define PNG_MAX_RAW (3u << 20) /* about 1000x750 in colour; Studio's own PNGs are 10 KB */

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* One sample of a row at full precision. */
static unsigned sample(const uint8_t *row, size_t index, unsigned depth)
{
    if (depth == 16) return row[index * 2] << 8 | row[index * 2 + 1];
    if (depth == 8) return row[index];
    const size_t bit = index * depth;
    return row[bit / 8] >> (8 - depth - bit % 8) & ((1u << depth) - 1);
}

static uint8_t to8(unsigned v, unsigned depth)
{
    return depth == 16 ? (uint8_t)(v >> 8) : depth == 8 ? (uint8_t)v : (uint8_t)(v * 255 / ((1u << depth) - 1));
}

static uint8_t on_white(unsigned g, unsigned a) { return (uint8_t)((g * a + 255 * (255 - a) + 127) / 255); }

image_status_t image_decode_png(image_read_t read, void *ctx, bool whole, uint8_t *gray, unsigned *width,
                                unsigned *height)
{
    static const uint8_t signature[8] = {137, 'P', 'N', 'G', '\r', '\n', 26, '\n'};
    uint8_t head[13], palette[256], palette_alpha[256];
    unsigned w = 0, h = 0, depth = 0, type = 0, colors = 0;
    int key[3] = {-1, -1, -1}; /* tRNS: the transparent gray or colour of types 0 and 2 */
    memset(palette_alpha, 255, sizeof(palette_alpha));
    uint8_t *data = NULL, *raw = NULL, *pixels = NULL;
    size_t data_len = 0, data_cap = 0;
    image_status_t status = IMAGE_PNG_BAD;
    if (read(ctx, head, 8) != 8 || memcmp(head, signature, 8)) goto done;
    for (bool first = true;; first = false) {
        uint8_t chunk[8];
        if (read(ctx, chunk, 8) != 8) goto done;
        const uint32_t len = be32(chunk);
        const char *name = (const char *)chunk + 4;
        if (len > 0x7fffffffu || first != !memcmp(name, "IHDR", 4)) goto done;
        if (!memcmp(name, "IHDR", 4)) {
            if (len != 13 || read(ctx, head, 13) != 13) goto done;
            w = be32(head);
            h = be32(head + 4);
            depth = head[8];
            type = head[9];
            const bool valid = (type == 0 && (depth == 1 || depth == 2 || depth == 4 || depth == 8 || depth == 16)) ||
                               (type == 3 && (depth == 1 || depth == 2 || depth == 4 || depth == 8)) ||
                               ((type == 2 || type == 4 || type == 6) && (depth == 8 || depth == 16));
            if (!w || !h || !valid || head[10] || head[11] || head[12] > 1) goto done;
            if (head[12]) { status = IMAGE_PNG_UNSUPPORTED; goto done; }
            if ((uint64_t)w * h > MAX_DECODED) { status = IMAGE_TOO_BIG; goto done; }
        } else if (!memcmp(name, "PLTE", 4)) {
            uint8_t rgb[3];
            if (len % 3 || len > 768) goto done;
            colors = len / 3;
            for (unsigned i = 0; i < colors; ++i) {
                if (read(ctx, rgb, 3) != 3) goto done;
                palette[i] = (uint8_t)((rgb[0] * 77 + rgb[1] * 150 + rgb[2] * 29 + 128) >> 8);
            }
        } else if (!memcmp(name, "tRNS", 4)) {
            uint8_t t[256];
            if (len > sizeof(t) || read(ctx, t, len) != len) goto done;
            if (type == 3) memcpy(palette_alpha, t, len);
            else if (type == 0 && len == 2) key[0] = t[0] << 8 | t[1];
            else if (type == 2 && len == 6) for (unsigned i = 0; i < 3; ++i) key[i] = t[i * 2] << 8 | t[i * 2 + 1];
        } else if (!memcmp(name, "IDAT", 4)) {
            if (len > PNG_MAX_COMPRESSED - data_len) { status = IMAGE_TOO_BIG; goto done; }
            if (data_len + len > data_cap) {
                size_t cap = data_cap ? data_cap : 65536;
                while (cap < data_len + len) cap *= 2;
                uint8_t *grown = big_alloc(cap);
                if (!grown) { status = IMAGE_NO_MEMORY; goto done; }
                if (data_len) memcpy(grown, data, data_len);
                big_free(data);
                data = grown;
                data_cap = cap;
            }
            if (read(ctx, data + data_len, len) != len) goto done;
            data_len += len;
        } else if (!memcmp(name, "IEND", 4)) {
            break;
        } else if (read(ctx, NULL, len) != len) {
            goto done;
        }
        if (read(ctx, NULL, 4) != 4) goto done; /* CRC */
    }
    if (!data_len || (type == 3 && !colors)) goto done;
    static const uint8_t channels_of[7] = {1, 0, 3, 1, 2, 0, 4};
    const unsigned channels = channels_of[type], pixel_bits = channels * depth, bpp = (pixel_bits + 7) / 8;
    const size_t stride = ((size_t)w * pixel_bits + 7) / 8;
    if ((uint64_t)(stride + 1) * h > PNG_MAX_RAW) { status = IMAGE_TOO_BIG; goto done; }
    raw = big_alloc((stride + 1) * h);
    pixels = big_alloc((size_t)w * h);
    if (!raw || !pixels) { status = IMAGE_NO_MEMORY; goto done; }
    if (!zlib_inflate(data, data_len, raw, (stride + 1) * h)) goto done;
    for (unsigned y = 0; y < h; ++y) {
        uint8_t *row = raw + (size_t)y * (stride + 1);
        if (row[0] > 4) goto done;
        unfilter_row(row + 1, y ? row - stride : NULL, stride, bpp, row[0]);
        row += 1;
        uint8_t *out = pixels + (size_t)y * w;
        for (unsigned x = 0; x < w; ++x) {
            const size_t i = (size_t)x * channels;
            unsigned g, a = 255;
            switch (type) {
            case 0: {
                const unsigned v = sample(row, i, depth);
                g = to8(v, depth);
                if ((int)v == key[0]) a = 0;
                break;
            }
            case 2: {
                const unsigned r = sample(row, i, depth), gr = sample(row, i + 1, depth), b = sample(row, i + 2, depth);
                g = (to8(r, depth) * 77u + to8(gr, depth) * 150u + to8(b, depth) * 29u + 128) >> 8;
                if ((int)r == key[0] && (int)gr == key[1] && (int)b == key[2]) a = 0;
                break;
            }
            case 3: {
                const unsigned index = sample(row, i, depth);
                if (index >= colors) goto done;
                g = palette[index];
                a = palette_alpha[index];
                break;
            }
            case 4:
                g = to8(sample(row, i, depth), depth);
                a = to8(sample(row, i + 1, depth), depth);
                break;
            default: {
                const unsigned r = to8(sample(row, i, depth), depth), gr = to8(sample(row, i + 1, depth), depth),
                               b = to8(sample(row, i + 2, depth), depth);
                g = (r * 77 + gr * 150 + b * 29 + 128) >> 8;
                a = to8(sample(row, i + 3, depth), depth);
                break;
            }
            }
            out[x] = a == 255 ? (uint8_t)g : on_white(g, a);
        }
    }
    if (width) *width = w;
    if (height) *height = h;
    resample(pixels, w, h, 1, whole, gray);
    status = IMAGE_OK;
done:
    big_free(data);
    big_free(raw);
    big_free(pixels);
    return status;
}

/* ---- Exact pictures ---- */

#define EXACT_SLACK 20 /* how far from 0, 85, 170 or 255 a value may be */

image_exact_t image_exact(const uint8_t *gray)
{
    unsigned used = 0;
    for (unsigned i = 0; i < IMAGE_PIXELS; ++i) {
        const unsigned level = (gray[i] + 42u) / 85u; /* 0 black .. 3 white */
        if (abs((int)gray[i] - (int)level * 85) > EXACT_SLACK) return IMAGE_EXACT_NONE;
        used |= 1u << level;
    }
    return used & 0x6 ? IMAGE_EXACT_GRAY : IMAGE_EXACT_BW;
}

void image_pack_exact(const uint8_t *gray, image_exact_t exact, uint8_t *out)
{
    memset(out, 0, exact == IMAGE_EXACT_BW ? IMAGE_BW_BYTES : IMAGE_GRAY_BYTES);
    for (unsigned i = 0; i < IMAGE_PIXELS; ++i) {
        const unsigned level = (gray[i] + 42u) / 85u;
        if (exact == IMAGE_EXACT_BW) {
            if (level >= 2) out[i / 8] |= (uint8_t)(0x80u >> (i % 8));
        } else {
            out[i / 4] |= (uint8_t)((3 - level) << (i % 4 * 2));
        }
    }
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
