#include "qs_weave.h"
#include "qs_proto.h"
#include <stdlib.h>
#include <string.h>

#define CONTROL 0x80
#define CMD_MASK 0x0f
#define FIRST 0x08
#define LAST 0x04
#define CMD_CONNECTION_REQUEST 0
#define CMD_CONNECTION_CONFIRM 1
#define CMD_ERROR 2
#define VERSION 1
#define SOCKET_INTRODUCTION 1
#define SOCKET_DISCONNECTION 2

static const uint8_t SERVICE_HASH[3] = {0xfc, 0x9f, 0x5e}; /* SHA-256("NearbySharing"), first 3 bytes */

void qs_weave_init(qs_weave_t *w, const qs_weave_cb_t *cb, unsigned max_packet)
{
    memset(w, 0, sizeof(*w));
    w->cb = *cb;
    w->max_packet = max_packet < QS_WEAVE_MIN_PACKET ? QS_WEAVE_MIN_PACKET : max_packet;
}

void qs_weave_free(qs_weave_t *w)
{
    free(w->in);
    free(w->out);
    w->in = w->out = NULL;
    w->in_len = w->in_cap = w->out_len = w->out_cap = 0;
}

static bool reserve(uint8_t **buf, size_t *cap, size_t need)
{
    if (need <= *cap) return true;
    size_t n = *cap ? *cap : 512;
    while (n < need) n *= 2;
    uint8_t *p = realloc(*buf, n);
    if (!p) return false;
    *buf = p;
    *cap = n;
    return true;
}

static bool on_connection_request(qs_weave_t *w, const uint8_t *p, size_t len)
{
    if (len < 7) return false;
    const unsigned min_version = (unsigned)p[1] << 8 | p[2], max_version = (unsigned)p[3] << 8 | p[4];
    if (min_version > VERSION || max_version < VERSION) return false;
    unsigned size = (unsigned)p[5] << 8 | p[6];
    if (size > QS_WEAVE_MAX_PACKET) size = QS_WEAVE_MAX_PACKET;
    if (size > w->max_packet) size = w->max_packet;
    if (size < QS_WEAVE_MIN_PACKET) size = QS_WEAVE_MIN_PACKET;
    const uint8_t confirm[5] = {CONTROL | CMD_CONNECTION_CONFIRM, 0, VERSION, (uint8_t)(size >> 8), (uint8_t)size};
    w->packet_size = size;
    w->counter = 1; /* the confirmation was packet 0 */
    w->in_len = w->out_len = 0;
    w->connected = true;
    return w->cb.notify(w->cb.ctx, confirm, sizeof(confirm));
}

/* A whole message from the phone: [service hash][4-byte length][frame], or a socket control message. */
static bool on_message(qs_weave_t *w, const uint8_t *m, size_t len)
{
    if (len < 3) return true;
    if (!m[0] && !m[1] && !m[2]) {
        /* SocketControlFrame: field 1 is its type. */
        if (len >= 5 && m[3] == 0x08 && m[4] == SOCKET_DISCONNECTION) { w->closed = true; return false; }
        return true; /* the introduction, or something newer */
    }
    if (memcmp(m, SERVICE_HASH, 3)) return true; /* another service on the same socket */
    if (len < 7) return false;
    const size_t frame_len = (size_t)m[3] << 24 | (size_t)m[4] << 16 | (size_t)m[5] << 8 | m[6];
    if (frame_len > QS_MAX_FRAME || frame_len != len - 7) return false;
    return w->cb.frame(w->cb.ctx, m + 7, frame_len);
}

bool qs_weave_input(qs_weave_t *w, const uint8_t *p, size_t len)
{
    if (!len) return true;
    const uint8_t header = p[0];
    if (header & CONTROL) {
        switch (header & CMD_MASK) {
        case CMD_CONNECTION_REQUEST: return on_connection_request(w, p, len);
        case CMD_ERROR: w->closed = true; return false;
        default: return true;
        }
    }
    if (!w->connected) return true; /* data before the socket is up: nothing to put it in */
    if (header & FIRST) w->in_len = 0;
    if (w->in_len + len - 1 > QS_MAX_FRAME + 7 || !reserve(&w->in, &w->in_cap, w->in_len + len - 1)) return false;
    memcpy(w->in + w->in_len, p + 1, len - 1);
    w->in_len += len - 1;
    if (!(header & LAST)) return true;
    const size_t n = w->in_len;
    w->in_len = 0;
    return on_message(w, w->in, n);
}

/* One frame ([4-byte length][message]) as packets: the service hash first, then as much as fits each time. */
static bool send_frame(qs_weave_t *w, const uint8_t *frame, size_t len)
{
    uint8_t packet[QS_WEAVE_MAX_PACKET];
    const size_t room = w->packet_size - 1, total = 3 + len;
    size_t done = 0;
    while (done < total) {
        const size_t n = total - done < room ? total - done : room;
        uint8_t header = (uint8_t)((w->counter & 7) << 4);
        if (!done) header |= FIRST;
        if (done + n == total) header |= LAST;
        packet[0] = header;
        for (size_t i = 0; i < n; ++i) {
            const size_t at = done + i;
            packet[1 + i] = at < 3 ? SERVICE_HASH[at] : frame[at - 3];
        }
        if (!w->cb.notify(w->cb.ctx, packet, n + 1)) return false;
        ++w->counter;
        done += n;
    }
    return true;
}

bool qs_weave_send(void *weave, const uint8_t *data, size_t len)
{
    qs_weave_t *w = weave;
    if (!w->connected || w->closed) return false;
    if (!reserve(&w->out, &w->out_cap, w->out_len + len)) return false;
    memcpy(w->out + w->out_len, data, len);
    w->out_len += len;
    while (w->out_len >= 4) {
        const size_t frame_len = (size_t)w->out[0] << 24 | (size_t)w->out[1] << 16 | (size_t)w->out[2] << 8 | w->out[3];
        if (frame_len > QS_MAX_FRAME) return false;
        if (w->out_len < 4 + frame_len) break;
        if (!send_frame(w, w->out, 4 + frame_len)) return false;
        memmove(w->out, w->out + 4 + frame_len, w->out_len - 4 - frame_len);
        w->out_len -= 4 + frame_len;
    }
    return true;
}

/* Presence data a Pixel appends to its own receiver advertisement, kept as rquickshare's BLE receiver sends it
 * (the layout phones were seen to accept). */
static const uint8_t PRESENCE[] = {
    0x03, 0x00, 0x82, 0x3f, 0xa0, 0x17, 0xfd, 0xf1, 0x70, 0x59, 0x6e, 0x1e, 0xd3, 0x4d, 0xe0, 0x92, 0x56, 0x4d,
    0x66, 0xd4, 0x29, 0x0f, 0x0f, 0x8f, 0x15, 0x05, 0x34, 0x7b, 0x13, 0x23, 0x01, 0xea, 0x7f, 0x92, 0xa8, 0xd8,
    0xd4, 0x61, 0x84, 0x15, 0x05, 0x3f, 0x00, 0x00, 0x84, 0x15, 0x06, 0x2d, 0x00, 0x00, 0x84, 0x15, 0x04, 0x7f,
    0x1f, 0x00, 0x84, 0x15, 0x07, 0x2d, 0x1f, 0x00, 0x83, 0x15, 0x01, 0x15, 0x7c,
};

size_t qs_ble_advertisement(const char endpoint_id[4], uint8_t device_type, const char *name, const uint8_t random16[16],
                            const uint8_t token[2], uint8_t *out, size_t size)
{
    size_t name_len = strlen(name);
    if (name_len > 64) name_len = 64;
    const size_t info_len = 1 + 16 + 1 + name_len;
    const size_t connection_len = 1 + 3 + 4 + 1 + info_len + 8;
    const size_t total = 1 + 3 + 4 + connection_len + 2 + sizeof(PRESENCE);
    if (total > size) return 0;
    uint8_t *p = out;
    *p++ = 0x48; /* mediums advertisement: version 2, socket version 2 */
    memcpy(p, SERVICE_HASH, 3); p += 3;
    *p++ = (uint8_t)(connection_len >> 24); *p++ = (uint8_t)(connection_len >> 16);
    *p++ = (uint8_t)(connection_len >> 8); *p++ = (uint8_t)connection_len;
    *p++ = 0x23; /* connections advertisement: version 1, point-to-point */
    memcpy(p, SERVICE_HASH, 3); p += 3;
    memcpy(p, endpoint_id, 4); p += 4;
    *p++ = (uint8_t)info_len;
    *p++ = (uint8_t)(1 << 5 | (device_type & 7) << 1); /* version 1, visible to everyone */
    memcpy(p, random16, 16); p += 16;
    *p++ = (uint8_t)name_len;
    memcpy(p, name, name_len); p += name_len;
    memset(p, 0, 8); p += 8; /* no classic Bluetooth address (this chip has none), no extras */
    *p++ = token[0];
    *p++ = token[1];
    memcpy(p, PRESENCE, sizeof(PRESENCE)); p += sizeof(PRESENCE);
    return (size_t)(p - out);
}
