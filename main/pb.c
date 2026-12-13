#include "pb.h"
#include <string.h>

static bool read_varint(pb_reader_t *r, uint64_t *out)
{
    uint64_t v = 0;
    for (unsigned shift = 0; shift < 64; shift += 7) {
        if (r->p >= r->end) return false;
        const uint8_t b = *r->p++;
        v |= (uint64_t)(b & 0x7f) << shift;
        if (!(b & 0x80)) { *out = v; return true; }
    }
    return false;
}

bool pb_next(pb_reader_t *r, pb_field_t *f)
{
    if (r->error || r->p >= r->end) return false;
    uint64_t key;
    if (!read_varint(r, &key) || (key >> 3) == 0 || (key >> 3) > 0x1fffffff) goto bad;
    *f = (pb_field_t){.number = (uint32_t)(key >> 3), .wire = (uint8_t)(key & 7)};
    switch (f->wire) {
    case PB_VARINT:
        if (!read_varint(r, &f->value)) goto bad;
        return true;
    case PB_FIXED64:
    case PB_FIXED32: {
        const size_t n = f->wire == PB_FIXED64 ? 8 : 4;
        if ((size_t)(r->end - r->p) < n) goto bad;
        for (size_t i = 0; i < n; ++i) f->value |= (uint64_t)r->p[i] << (8 * i);
        r->p += n;
        return true;
    }
    case PB_BYTES: {
        uint64_t len;
        if (!read_varint(r, &len) || len > (uint64_t)(r->end - r->p)) goto bad;
        f->data = r->p;
        f->len = (size_t)len;
        r->p += len;
        return true;
    }
    default:
        goto bad;
    }
bad:
    r->error = true;
    return false;
}

bool pb_get_varint(const uint8_t *msg, size_t len, uint32_t number, uint64_t *out)
{
    pb_reader_t r = pb_reader(msg, len);
    pb_field_t f;
    bool found = false;
    while (pb_next(&r, &f))
        if (f.number == number && f.wire == PB_VARINT) { *out = f.value; found = true; }
    return found && !r.error;
}

bool pb_get_bytes(const uint8_t *msg, size_t len, uint32_t number, const uint8_t **data, size_t *data_len)
{
    pb_reader_t r = pb_reader(msg, len);
    pb_field_t f;
    bool found = false;
    while (pb_next(&r, &f))
        if (f.number == number && f.wire == PB_BYTES) { *data = f.data; *data_len = f.len; found = true; }
    return found && !r.error;
}

static void put_raw_varint(pb_writer_t *w, uint64_t v)
{
    do {
        uint8_t b = v & 0x7f;
        v >>= 7;
        if (v) b |= 0x80;
        if (w->len < w->cap) w->buf[w->len++] = b;
        else w->overflow = true;
    } while (v);
}

void pb_put_varint(pb_writer_t *w, uint32_t number, uint64_t value)
{
    put_raw_varint(w, (uint64_t)number << 3 | PB_VARINT);
    put_raw_varint(w, value);
}

void pb_put_bytes(pb_writer_t *w, uint32_t number, const void *data, size_t len)
{
    put_raw_varint(w, (uint64_t)number << 3 | PB_BYTES);
    put_raw_varint(w, len);
    if (len > w->cap - w->len || w->len > w->cap) { w->overflow = true; return; }
    if (len) memmove(w->buf + w->len, data, len);
    w->len += len;
}
