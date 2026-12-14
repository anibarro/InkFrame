#include "qs_weave.h"
#include "qs_proto.h"
#include "psa/crypto.h"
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

size_t qs_ble_advertisement(const char endpoint_id[4], uint8_t device_type, const char *name, const uint8_t random16[16],
                            const uint8_t token[2], uint8_t *out, size_t size)
{
    size_t name_len = strlen(name);
    if (name_len > 64) name_len = 64;
    const size_t info_len = 1 + 16 + 1 + name_len;
    const size_t connection_len = 1 + 3 + 4 + 1 + info_len + 8;
    const size_t total = 1 + 3 + 4 + connection_len + 2;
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
    /* No extra fields. A Pixel's (L2CAP PSM + instant-connection block), copied here before, made a Galaxy Tab's
     * send fail at once with "Can't find MAC Address": those fields promise things this board doesn't have. */
    return (size_t)(p - out);
}

/* MurmurHash3_x64_128 (Austin Appleby, public domain), seed 0, first 64 bits: what Nearby's bloom filter uses. */
static uint64_t rotl64(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }

static uint64_t fmix64(uint64_t k)
{
    k ^= k >> 33; k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33; k *= 0xc4ceb9fe1a85ec53ULL;
    k ^= k >> 33;
    return k;
}

static uint64_t le64(const uint8_t *p, size_t n)
{
    uint64_t v = 0;
    for (size_t i = 0; i < n; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static uint64_t murmur3_low64(const uint8_t *data, size_t len)
{
    const uint64_t c1 = 0x87c37b91114253d5ULL, c2 = 0x4cf5ad432745937fULL;
    uint64_t h1 = 0, h2 = 0;
    size_t blocks = len / 16;
    for (size_t i = 0; i < blocks; i++) {
        uint64_t k1 = le64(data + i * 16, 8), k2 = le64(data + i * 16 + 8, 8);
        k1 *= c1; k1 = rotl64(k1, 31); k1 *= c2; h1 ^= k1;
        h1 = rotl64(h1, 27); h1 += h2; h1 = h1 * 5 + 0x52dce729;
        k2 *= c2; k2 = rotl64(k2, 33); k2 *= c1; h2 ^= k2;
        h2 = rotl64(h2, 31); h2 += h1; h2 = h2 * 5 + 0x38495ab5;
    }
    const uint8_t *tail = data + blocks * 16;
    size_t rest = len & 15;
    if (rest > 8) {
        uint64_t k2 = le64(tail + 8, rest - 8);
        k2 *= c2; k2 = rotl64(k2, 33); k2 *= c1; h2 ^= k2;
    }
    if (rest) {
        uint64_t k1 = le64(tail, rest > 8 ? 8 : rest);
        k1 *= c1; k1 = rotl64(k1, 31); k1 *= c2; h1 ^= k1;
    }
    h1 ^= len; h2 ^= len;
    h1 += h2; h2 += h1;
    h1 = fmix64(h1); h2 = fmix64(h2);
    h1 += h2;
    return h1;
}

static void bloom_add(uint8_t filter[10], const uint8_t *s, size_t len)
{
    uint64_t h = murmur3_low64(s, len);
    uint32_t h1 = (uint32_t)h, h2 = (uint32_t)(h >> 32);
    for (uint32_t i = 1; i <= 5; i++) {
        int32_t combined = (int32_t)(h1 + i * h2);
        if (combined < 0) combined = ~combined;
        unsigned bit = (unsigned)combined % 80;
        filter[bit / 8] |= (uint8_t)(1u << (bit % 8));
    }
}

static bool hash4(const uint8_t *data, size_t len, uint8_t out[4])
{
    uint8_t full[32];
    size_t n = 0;
    if (psa_hash_compute(PSA_ALG_SHA_256, data, len, full, sizeof(full), &n) != PSA_SUCCESS) return false;
    memcpy(out, full, 4);
    return true;
}

bool qs_ble_header(const uint8_t *advert, size_t advert_len, const uint8_t dummy_id[128], bool extended,
                   uint8_t out[QS_BLE_HEADER_LEN])
{
    static const char SERVICE_ID[] = "NearbySharing";
    memset(out, 0, QS_BLE_HEADER_LEN);
    out[0] = (uint8_t)(2 << 5 | (extended ? 1 : 0) << 4 | 1); /* version 2, one slot */
    bloom_add(out + 1, dummy_id, 128);
    bloom_add(out + 1, (const uint8_t *)SERVICE_ID, sizeof(SERVICE_ID) - 1);
    /* The hash chains over the slots: SHA-256(dummy), then SHA-256(previous hash + slot advertisement). */
    uint8_t *chain = malloc(4 + advert_len);
    if (!chain) return false;
    bool ok = hash4(dummy_id, 128, chain);
    memcpy(chain + 4, advert, advert_len);
    ok = ok && hash4(chain, 4 + advert_len, out + 11);
    free(chain);
    /* out[15..16]: L2CAP PSM 0, we take connections over GATT. */
    return ok;
}
