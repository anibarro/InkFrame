#include "qs_mdns.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>

enum { TYPE_A = 1, TYPE_PTR = 12, TYPE_TXT = 16, TYPE_SRV = 33, TYPE_ANY = 255 };
#define CLASS_IN 1
#define CACHE_FLUSH 0x8000
#define SERVICES "_services._dns-sd._udp.local"

typedef struct {
    uint8_t *buf;
    size_t cap, len;
    bool overflow;
} out_t;

static void put(out_t *o, const void *data, size_t n)
{
    if (o->overflow || n > o->cap - o->len) { o->overflow = true; return; }
    memcpy(o->buf + o->len, data, n);
    o->len += n;
}

static void put16(out_t *o, uint16_t v) { put(o, (uint8_t[]){(uint8_t)(v >> 8), (uint8_t)v}, 2); }
static void put32(out_t *o, uint32_t v) { put16(o, (uint16_t)(v >> 16)); put16(o, (uint16_t)v); }

/* A dotted name as labels; the first label may contain anything but a dot (instance names do not). */
static void put_name(out_t *o, const char *name)
{
    while (*name) {
        const char *dot = strchr(name, '.');
        const size_t n = dot ? (size_t)(dot - name) : strlen(name);
        if (!n || n > 63) { o->overflow = true; return; }
        put(o, (uint8_t[]){(uint8_t)n}, 1);
        put(o, name, n);
        name += n + (dot ? 1 : 0);
    }
    put(o, (uint8_t[]){0}, 1);
}

static void record_head(out_t *o, const char *name, uint16_t type, bool unique, uint32_t ttl, bool unicast)
{
    put_name(o, name);
    put16(o, type);
    put16(o, (uint16_t)(CLASS_IN | (unique && !unicast ? CACHE_FLUSH : 0)));
    put32(o, ttl);
}

/* Record data goes after a 2-byte length that is filled in once the data is written. */
static size_t rdata_start(out_t *o) { put16(o, 0); return o->len; }
static void rdata_end(out_t *o, size_t start)
{
    if (o->overflow) return;
    const size_t n = o->len - start;
    o->buf[start - 2] = (uint8_t)(n >> 8);
    o->buf[start - 1] = (uint8_t)n;
}

static void full_instance(const qs_mdns_t *svc, char *out, size_t size) { snprintf(out, size, "%s.%s", svc->instance, QS_MDNS_SERVICE); }
static void full_host(const qs_mdns_t *svc, char *out, size_t size) { snprintf(out, size, "%s.local", svc->host); }

static void rec_ptr(out_t *o, const char *name, const char *target, uint32_t ttl, bool unicast)
{
    record_head(o, name, TYPE_PTR, false, ttl, unicast);
    const size_t s = rdata_start(o);
    put_name(o, target);
    rdata_end(o, s);
}

static void rec_srv(out_t *o, const qs_mdns_t *svc, uint32_t ttl, bool unicast)
{
    char inst[96], host[64];
    full_instance(svc, inst, sizeof(inst));
    full_host(svc, host, sizeof(host));
    record_head(o, inst, TYPE_SRV, true, ttl, unicast);
    const size_t s = rdata_start(o);
    put16(o, 0); put16(o, 0); put16(o, svc->port);
    put_name(o, host);
    rdata_end(o, s);
}

static void rec_txt(out_t *o, const qs_mdns_t *svc, uint32_t ttl, bool unicast)
{
    char inst[96], entry[200];
    full_instance(svc, inst, sizeof(inst));
    const int n = snprintf(entry, sizeof(entry), "n=%s", svc->txt_n);
    record_head(o, inst, TYPE_TXT, true, ttl, unicast);
    const size_t s = rdata_start(o);
    if (n <= 0 || n > 255) { o->overflow = true; return; }
    put(o, (uint8_t[]){(uint8_t)n}, 1);
    put(o, entry, (size_t)n);
    rdata_end(o, s);
}

static void rec_a(out_t *o, const qs_mdns_t *svc, uint32_t ttl, bool unicast)
{
    char host[64];
    full_host(svc, host, sizeof(host));
    record_head(o, host, TYPE_A, true, ttl, unicast);
    const size_t s = rdata_start(o);
    put(o, svc->ip, 4);
    rdata_end(o, s);
}

/* Reads a possibly compressed name at *pos into dotted text; false if malformed. */
static bool read_name(const uint8_t *msg, size_t len, size_t *pos, char *out, size_t size)
{
    size_t p = *pos, n = 0;
    bool jumped = false;
    for (int hops = 0; hops < 32; ) {
        if (p >= len) return false;
        const uint8_t l = msg[p];
        if (!l) {
            if (!jumped) *pos = p + 1;
            out[n] = 0;
            return true;
        }
        if ((l & 0xc0) == 0xc0) {
            if (p + 1 >= len) return false;
            if (!jumped) *pos = p + 2;
            p = (size_t)(l & 0x3f) << 8 | msg[p + 1];
            jumped = true;
            ++hops;
            continue;
        }
        if (l & 0xc0 || p + 1 + l > len || n + l + 2 > size) return false;
        if (n) out[n++] = '.';
        memcpy(out + n, msg + p + 1, l);
        n += l;
        p += 1 + l;
    }
    return false;
}

enum { WANT_PTR = 1, WANT_SRV = 2, WANT_TXT = 4, WANT_A = 8, WANT_SERVICES = 16 };

size_t qs_mdns_answer(const qs_mdns_t *svc, const uint8_t *query, size_t len, bool unicast, uint8_t *out, size_t cap)
{
    if (len < 12 || (query[2] & 0x80) || (query[2] & 0x78)) return 0; /* a response, or not a standard query */
    const unsigned questions = (unsigned)query[4] << 8 | query[5];
    char inst[96], host[64], name[256];
    full_instance(svc, inst, sizeof(inst));
    full_host(svc, host, sizeof(host));
    unsigned want = 0;
    size_t pos = 12;
    for (unsigned q = 0; q < questions; ++q) {
        if (!read_name(query, len, &pos, name, sizeof(name)) || pos + 4 > len) break;
        const unsigned type = (unsigned)query[pos] << 8 | query[pos + 1];
        pos += 4;
        const bool any = type == TYPE_ANY;
        if (!strcasecmp(name, QS_MDNS_SERVICE) && (any || type == TYPE_PTR)) want |= WANT_PTR | WANT_SRV | WANT_TXT | WANT_A;
        else if (!strcasecmp(name, SERVICES) && (any || type == TYPE_PTR)) want |= WANT_SERVICES;
        else if (!strcasecmp(name, inst) && (any || type == TYPE_SRV || type == TYPE_TXT)) want |= WANT_SRV | WANT_TXT | WANT_A;
        else if (!strcasecmp(name, host) && (any || type == TYPE_A)) want |= WANT_A;
    }
    if (!want) return 0;
    out_t o = {out, cap, 0, false};
    const uint32_t ttl = QS_MDNS_TTL;
    const unsigned answers = !!(want & WANT_PTR) + !!(want & WANT_SERVICES) + !!(want & WANT_SRV) + !!(want & WANT_TXT) + !!(want & WANT_A);
    put16(&o, unicast ? (uint16_t)(query[0] << 8 | query[1]) : 0);
    put16(&o, 0x8400); /* response, authoritative */
    put16(&o, 0);
    put16(&o, (uint16_t)answers);
    put16(&o, 0);
    put16(&o, 0);
    if (want & WANT_SERVICES) rec_ptr(&o, SERVICES, QS_MDNS_SERVICE, ttl, unicast);
    if (want & WANT_PTR) rec_ptr(&o, QS_MDNS_SERVICE, inst, ttl, unicast);
    if (want & WANT_SRV) rec_srv(&o, svc, ttl, unicast);
    if (want & WANT_TXT) rec_txt(&o, svc, ttl, unicast);
    if (want & WANT_A) rec_a(&o, svc, ttl, unicast);
    return o.overflow ? 0 : o.len;
}

size_t qs_mdns_announce(const qs_mdns_t *svc, uint32_t ttl, uint8_t *out, size_t cap)
{
    char inst[96];
    full_instance(svc, inst, sizeof(inst));
    out_t o = {out, cap, 0, false};
    put16(&o, 0); put16(&o, 0x8400); put16(&o, 0); put16(&o, 4); put16(&o, 0); put16(&o, 0);
    rec_ptr(&o, QS_MDNS_SERVICE, inst, ttl, false);
    rec_srv(&o, svc, ttl, false);
    rec_txt(&o, svc, ttl, false);
    rec_a(&o, svc, ttl, false);
    return o.overflow ? 0 : o.len;
}
