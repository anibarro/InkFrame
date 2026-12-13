#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Just enough multicast DNS for the phone to find the receiver: answers questions about the Quick Share
 * service type, our instance of it, and our host name, and builds the unsolicited announcements and the
 * goodbye. Packets only; the caller owns the UDP socket. Independent of ESP-IDF for the host tests. */

#define QS_MDNS_PORT 5353
#define QS_MDNS_GROUP "224.0.0.251"
#define QS_MDNS_SERVICE "_FC9F5ED42C8A._tcp.local"
#define QS_MDNS_TTL 120

typedef struct {
    char instance[24]; /* qs_service_name */
    char host[32];     /* without .local */
    char txt_n[160];   /* the value of the "n" TXT entry (qs_endpoint_info) */
    uint8_t ip[4];
    uint16_t port;
} qs_mdns_t;

/* The response to a query, or 0 when it asks nothing about us. unicast: the asker is a one-shot resolver
 * (source port not 5353) that wants the answer sent back to it directly. */
size_t qs_mdns_answer(const qs_mdns_t *svc, const uint8_t *query, size_t len, bool unicast, uint8_t *out, size_t cap);
/* Every record, unasked: ttl QS_MDNS_TTL to announce, 0 to say goodbye. */
size_t qs_mdns_announce(const qs_mdns_t *svc, uint32_t ttl, uint8_t *out, size_t cap);
