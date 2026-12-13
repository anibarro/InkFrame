#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The little of protobuf Quick Share needs: walking the fields of a message, and writing varints and
 * length-delimited fields. Independent of ESP-IDF so it runs in the host tests. */

enum { PB_VARINT = 0, PB_FIXED64 = 1, PB_BYTES = 2, PB_FIXED32 = 5 };

typedef struct {
    uint32_t number;
    uint8_t wire;
    uint64_t value;      /* PB_VARINT and the fixed types */
    const uint8_t *data; /* PB_BYTES */
    size_t len;
} pb_field_t;

typedef struct {
    const uint8_t *p, *end;
    bool error;
} pb_reader_t;

static inline pb_reader_t pb_reader(const uint8_t *data, size_t len) { return (pb_reader_t){data, data + len, false}; }
/* The next field; false at the end of the message or on malformed data (then error is set). */
bool pb_next(pb_reader_t *r, pb_field_t *f);

/* The last occurrence of a field, as protobuf does for non-repeated fields. False if absent or malformed. */
bool pb_get_varint(const uint8_t *msg, size_t len, uint32_t number, uint64_t *out);
bool pb_get_bytes(const uint8_t *msg, size_t len, uint32_t number, const uint8_t **data, size_t *data_len);

typedef struct {
    uint8_t *buf;
    size_t cap, len;
    bool overflow;
} pb_writer_t;

static inline pb_writer_t pb_writer(uint8_t *buf, size_t cap) { return (pb_writer_t){buf, cap, 0, false}; }
void pb_put_varint(pb_writer_t *w, uint32_t number, uint64_t value);
void pb_put_bytes(pb_writer_t *w, uint32_t number, const void *data, size_t len);
static inline void pb_put_string(pb_writer_t *w, uint32_t number, const char *s)
{
    size_t n = 0;
    while (s[n]) ++n;
    pb_put_bytes(w, number, s, n);
}
/* Appends another writer's message as a length-delimited field. */
static inline void pb_put_message(pb_writer_t *w, uint32_t number, const pb_writer_t *inner)
{
    if (inner->overflow) w->overflow = true;
    pb_put_bytes(w, number, inner->buf, inner->len);
}
